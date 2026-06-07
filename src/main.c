/* main.c — SPECTRA interpreter entry point */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include "lexer.h"
#include "parser.h"
#include "interpreter.h"
#include "repl.h"
#include "simulator.h"
#include "compiler_bc.h"
#include "vm.h"
#include "codegen.h"
#include "codegen_wasm.h"
#include "typechecker.h"
#include "spsig.h"
#include "trust.h"
#include "lsp.h"
#include "audit.h"
#include "debugger.h"

/* Forward declarations */
static int run_fmt(const char* path);
static int run_check(const char* path);

#ifdef _WIN32
#include <windows.h>
#include <sys/stat.h>
#include <io.h>      /* _dup, _dup2, _fileno */
#define SLEEP_MS(ms) Sleep(ms)
#else
#include <unistd.h>
#include <sys/stat.h>
#include <dirent.h>
#define SLEEP_MS(ms) usleep((ms) * 1000)
#endif

/* Get file modification time (seconds since epoch). Returns 0 on error. */
static long get_file_mtime(const char* path) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return (long)st.st_mtime;
}

/* =========================================================
 * print_help
 * ========================================================= */

static void print_help(void) {
    printf(
        "SPECTRA v0.2.0 \xe2\x80\x94 Spectral Language Runtime\n"
        "\n"
        "Usage:\n"
        "  spectra                    Start interactive REPL\n"
        "  spectra repl               Start interactive REPL (explicit)\n"
        "  spectra run <file.sp>      Interpret and run a file\n"
        "  spectra run --untrusted <file.sp>\n"
        "                             Sandboxed mode: only natives whose\n"
        "                             capability is named in 'requires X, Y'\n"
        "                             may be called (pure ops always allowed).\n"
        "  spectra run --signed <file.sp>\n"
        "                             Verify peer signature, apply trust caps.\n"
        "  spectra sign --as <peer> <file.sp>\n"
        "                             Prepend a `# spectra-sig:` header\n"
        "                             signed with the peer's key from trust file.\n"
        "  spectra trust list         Show configured peers and their caps.\n"
        "  spectra vm  <file.sp>      Compile to bytecode and run via VM (faster)\n"
        "  spectra vmtest <file.sp>   Run via VM in test mode (test blocks active)\n"
        "  spectra test <file.sp>     Run file in test mode (execute test blocks)\n"
        "  spectra watch <file.sp>    Watch file and re-run on change\n"
        "  spectra fmt <file.sp>      Pretty-print / auto-format source\n"
        "  spectra check <file.sp>    Static analysis (undefined vars, arg counts)\n"
        "  spectra doc <file.sp>      Extract and print function docstrings\n"
        "  spectra typecheck <file.sp> Static type checking (annotated code only)\n"
        "  spectra compile <file.sp>  Transpile to C (writes <file>.c beside source)\n"
        "  spectra sim <file.sp>      Run with wave state visualizer\n"
        "  spectra tokens <file.sp>   Dump token stream\n"
        "  spectra ast <file.sp>      Dump abstract syntax tree\n"
        "  spectra version            Show version\n"
        "  spectra lsp                Run LSP server (stdin/stdout JSON-RPC)\n"
        "  spectra debug [file.sp]   Run DAP debugger server (stdin/stdout JSON-RPC)\n"
        "  spectra notebook [f.spnb]  Multi-cell REPL notebook (saved to JSON)\n"
        "  spectra spm <sub> [args]   Package manager (install/remove/list/update/init/search/info)\n"
        "  spectra help               Show this help\n"
        "\n"
        "Examples:\n"
        "  spectra run examples/hello.sp\n"
        "  spectra sim examples/wave_demo.sp\n"
        "  spectra\n"
    );
}

/* =========================================================
 * run_file — lex, parse, and interpret a .sp source file
 * sim = 1 enables the wave visualizer
 * Returns 0 on success, 1 on any error.
 * ========================================================= */

static int run_file_test(const char* path, int test_mode);

/* Verify the signature header of `src` against the trust file.
 * On success, applies the peer's granted capabilities to the interpreter
 * (strict mode + peer caps).  On failure, prints to stderr and returns 0. */
static int apply_signed_caps(const char* src, Interpreter* interp) {
    char peer_name[64];
    char sig_hex[65];
    size_t body_off = 0;
    if (!spsig_parse_header(src, peer_name, sig_hex, &body_off)) {
        fprintf(stderr, "[SPECTRA] --signed requires a `# spectra-sig: <peer> <hex>` header on line 1\n");
        return 0;
    }
    TrustTable t;
    trust_load(&t);
    const TrustPeer* peer = trust_find(&t, peer_name);
    if (!peer) {
        fprintf(stderr, "[SPECTRA] no trust entry for peer '%s' "
                        "(check ~/.spectra/trust.json or $SPECTRA_TRUST_FILE)\n",
                peer_name);
        return 0;
    }
    if (peer->scheme == TRUST_SCHEME_ED25519) {
        fprintf(stderr, "[SPECTRA] peer '%s' uses Ed25519 — asymmetric scheme is "
                        "not yet implemented in this build.  Re-issue trust with "
                        "HMAC for now, or rebuild against a libsodium-linked binary.\n",
                peer_name);
        return 0;
    }
    /* ───────────────────────────────────────────────────────────────
     * Security check ORDER (don't reorder — attacker model relies on it):
     *
     *   1. HMAC signature verify       (proves provenance)
     *   2. Nonce + timestamp check     (proves freshness)
     *   3. Persist nonce to LRU file   (happens inside check, only
     *                                   after every prior check passed)
     *
     * If we did (2) or (3) before (1), an attacker could spam the LRU
     * file with bogus nonces (DoS) without ever proving they hold a key.
     * ─────────────────────────────────────────────────────────────── */
    if (!spsig_verify(src, body_off, sig_hex, peer->key, peer->key_len)) {
        fprintf(stderr, "[SPECTRA] signature for peer '%s' did NOT verify — refusing to run\n",
                peer_name);
        return 0;
    }
    /* Replay protection — nonce + timestamp must be present and fresh.
     * (Nonce is persisted only on accept, inside the function below.) */
    if (!spsig_check_nonce_and_ts(src + body_off, /*strict=*/1)) {
        fprintf(stderr, "[SPECTRA] replay check failed for peer '%s' — refusing\n",
                peer_name);
        return 0;
    }
    /* Apply the peer's capabilities + force strict mode, then lock so
     * the source can't widen via `requires *`.  Trust-ladder grants go
     * through cap_set_grant_trusted which bypasses the lock.            */
    cap_set_restrict(&interp->caps);
    for (int i = 0; i < peer->caps.count; i++)
        cap_set_grant_trusted(&interp->caps, peer->caps.caps[i]);
    cap_set_lock(&interp->caps);
    fprintf(stderr, "[SPECTRA] signed by '%s' — %d capabilities granted\n",
            peer_name, peer->caps.count);
    return 1;
}

static int run_file(const char* path, int sim, int untrusted) {
    /* ── Read ── */
    FILE* f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "[SPECTRA] Error: cannot open '%s'\n", path);
        return 1;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    char* src = (char*)malloc((size_t)sz + 1);
    if (!src) {
        fprintf(stderr, "[SPECTRA] Out of memory\n");
        fclose(f);
        return 1;
    }
    fread(src, 1, (size_t)sz, f);
    src[sz] = '\0';
    fclose(f);

    /* ── Lex ── */
    Lexer* lex = lexer_new(src);
    if (!lexer_tokenize(lex)) {
        fprintf(stderr, "[SPECTRA] Lex error: %s\n", lex->error_msg);
        lexer_free(lex);
        free(src);
        return 1;
    }

    /* ── Parse ── */
    Parser* parser = parser_new(lex->tokens, lex->tok_count);
    ASTNode* program = parser_parse(parser);
    if (!program || parser->had_error) {
        if (parser->error_count > 0) {
            for (int ei = 0; ei < parser->error_count; ei++)
                fprintf(stderr, "[SPECTRA] Parse error: %s\n", parser->error_msgs[ei]);
        } else {
            fprintf(stderr, "[SPECTRA] Parse error: %s\n", parser->error_msg);
        }
        parser_free(parser);
        lexer_free(lex);
        free(src);
        return 1;
    }

    /* ── Interpret ── */
    /* interp_new() already calls register_builtins internally. */
    Interpreter* interp = interp_new();
    interp->sim_mode = sim;
    /* Set source_dir so file-based imports can resolve relative paths */
    {
        char tmp[512]; strncpy(tmp, path, sizeof(tmp)-1); tmp[sizeof(tmp)-1]='\0';
        char* sl = strrchr(tmp, '/');
        char* bs = strrchr(tmp, '\\');
        char* sep = sl > bs ? sl : bs;
        if (sep) { *sep = '\0'; strncpy(interp->source_dir, tmp, sizeof(interp->source_dir)-1); }
        else { interp->source_dir[0] = '.'; interp->source_dir[1] = '\0'; }
    }
    if (untrusted) {
        /* --untrusted: strict + locked.  The source's `requires X` (or
         * even `requires *`) is rejected, so the sandbox cannot be
         * widened by the program itself.                                 */
        cap_set_restrict(&interp->caps);
        cap_set_lock(&interp->caps);
    }
    /* --signed flag is signalled by `untrusted == 2` (a small convention
     * to avoid threading another argument through every caller). */
    if (untrusted == 2) {
        if (!apply_signed_caps(src, interp)) {
            interp_free(interp);
            parser_free(parser); lexer_free(lex); node_free(program); free(src);
            return 1;
        }
    }

    int ok = interp_run(interp, program);
    if (!ok) {
        fprintf(stderr, "[SPECTRA] Runtime error at line %d: %s\n",
                interp->error_line, interp->error_msg);
    }

    interp_free(interp);
    interp_free_global_caches(); /* C.7: free struct/enum ctx global lists */
    parser_free(parser);
    lexer_free(lex);
    node_free(program);
    free(src);
    return ok ? 0 : 1;
}

/* run_file_test — run file in test mode, printing summary */
static int run_file_test(const char* path, int test_mode) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "[SPECTRA] Error: cannot open '%s'\n", path);
        return 1;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    char* src = (char*)malloc((size_t)sz + 1);
    if (!src) { fclose(f); return 1; }
    fread(src, 1, (size_t)sz, f);
    src[sz] = '\0';
    fclose(f);

    Lexer* lex = lexer_new(src);
    if (!lexer_tokenize(lex)) {
        fprintf(stderr, "[SPECTRA] Lex error: %s\n", lex->error_msg);
        lexer_free(lex); free(src); return 1;
    }
    Parser* parser = parser_new(lex->tokens, lex->tok_count);
    ASTNode* program = parser_parse(parser);
    if (!program || parser->had_error) {
        if (parser->error_count > 0) {
            for (int ei = 0; ei < parser->error_count; ei++)
                fprintf(stderr, "[SPECTRA] Parse error: %s\n", parser->error_msgs[ei]);
        } else {
            fprintf(stderr, "[SPECTRA] Parse error: %s\n", parser->error_msg);
        }
        parser_free(parser); lexer_free(lex); free(src); return 1;
    }

    Interpreter* interp = interp_new();
    interp->test_mode = test_mode;

    int ok = interp_run(interp, program);
    if (!ok) {
        fprintf(stderr, "[SPECTRA] Runtime error at line %d: %s\n",
                interp->error_line, interp->error_msg);
    }

    /* LOGIC-5 fix: capture counters before interp_free; interp==NULL is always
     * false after interp_free (pointer not zeroed), so the original expression
     * was dead code that silently swallowed non-zero tests_failed. */
    int tests_passed = interp->tests_passed;
    int tests_failed = interp->tests_failed;

    if (test_mode) {
        printf("\n[TEST SUMMARY] passed=%d  failed=%d\n", tests_passed, tests_failed);
    }

    interp_free(interp);
    interp_free_global_caches(); /* C.7: free struct/enum ctx global lists */
    parser_free(parser);
    lexer_free(lex);
    node_free(program);
    free(src);
    return (ok && (!test_mode || tests_failed == 0)) ? 0 : 1;
}

/* =========================================================
 * run_vm — lex, parse, compile to bytecode, and execute via VM
 * Returns 0 on success, 1 on any error.
 * ========================================================= */

static int run_vm(const char* path, int sim, int test_mode, int no_jit) {
    /* ── Read ── */
    FILE* f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "[SPECTRA] Error: cannot open '%s'\n", path);
        return 1;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    char* src = (char*)malloc((size_t)sz + 1);
    if (!src) {
        fprintf(stderr, "[SPECTRA] Out of memory\n");
        fclose(f);
        return 1;
    }
    fread(src, 1, (size_t)sz, f);
    src[sz] = '\0';
    fclose(f);

    /* ── Lex ── */
    Lexer* lex = lexer_new(src);
    if (!lexer_tokenize(lex)) {
        fprintf(stderr, "[SPECTRA] Lex error: %s\n", lex->error_msg);
        lexer_free(lex);
        free(src);
        return 1;
    }

    /* ── Parse ── */
    Parser* parser = parser_new(lex->tokens, lex->tok_count);
    ASTNode* program = parser_parse(parser);
    if (!program || parser->had_error) {
        if (parser->error_count > 0) {
            for (int ei = 0; ei < parser->error_count; ei++)
                fprintf(stderr, "[SPECTRA] Parse error: %s\n", parser->error_msgs[ei]);
        } else {
            fprintf(stderr, "[SPECTRA] Parse error: %s\n", parser->error_msg);
        }
        parser_free(parser);
        lexer_free(lex);
        free(src);
        return 1;
    }

    /* ── Compile to bytecode ── */
    Chunk chunk;
    chunk_init(&chunk);
    char compile_err[256] = {0};
    int ok = bc_compile(program, &chunk, compile_err);
    if (!ok) {
        fprintf(stderr, "[SPECTRA] Compile error: %s\n", compile_err);
        chunk_free(&chunk);
        node_free(program);
        parser_free(parser);
        lexer_free(lex);
        free(src);
        return 1;
    }

    /* ── Execute ── */
    VM* vm = vm_new();
    vm->sim_mode  = sim;
    vm->test_mode = test_mode;
    if (no_jit) vm_set_jit(vm, 0);
    /* Set source_dir so VM import stubs resolve relative paths */
    {
        char tmp[512]; strncpy(tmp, path, sizeof(tmp)-1); tmp[sizeof(tmp)-1]='\0';
        char* sl = strrchr(tmp, '/');
        char* bs = strrchr(tmp, '\\');
        char* sep = sl > bs ? sl : bs;
        if (sep) { *sep = '\0'; strncpy(vm->source_dir, tmp, sizeof(vm->source_dir)-1); }
        else { vm->source_dir[0] = '.'; vm->source_dir[1] = '\0'; }
    }
    int vm_ok = vm_run(vm, &chunk);

    /* Test summary */
    int tests_passed = vm->tests_passed;
    int tests_failed = vm->tests_failed;

    vm_free(vm);
    chunk_free(&chunk);
    node_free(program);
    parser_free(parser);
    lexer_free(lex);
    free(src);

    if (test_mode) {
        printf("\n[TEST SUMMARY] passed=%d  failed=%d\n",
               tests_passed, tests_failed);
        return (vm_ok && tests_failed == 0) ? 0 : 1;
    }
    return vm_ok ? 0 : 1;
}

/* =========================================================
 * run_fmt — pretty-print / auto-format a .sp source file
 *
 * Algorithm:
 *   1. Tokenize the source.
 *   2. Walk the token stream, tracking indent level via INDENT/DEDENT.
 *   3. Re-emit tokens with canonical spacing:
 *        - 4 spaces per indent level at the start of each logical line
 *        - single space around binary operators and after commas
 *        - no trailing whitespace
 *   4. Print the result to stdout (pipe or redirect to update the file).
 * ========================================================= */

/* Returns 1 if tok kind is an infix binary operator needing spaces */
static int is_infix_op(TokKind k) {
    switch (k) {
        case TOK_PLUS: case TOK_MINUS: case TOK_STAR: case TOK_SLASH:
        case TOK_PERCENT: case TOK_POWER: case TOK_FLOOR_DIV:
        case TOK_EQ: case TOK_NEQ: case TOK_LT: case TOK_GT:
        case TOK_LTE: case TOK_GTE: case TOK_ASSIGN:
        case TOK_PLUS_ASSIGN: case TOK_MINUS_ASSIGN: case TOK_STAR_ASSIGN:
        case TOK_AND: case TOK_OR: case TOK_IN:
        case TOK_PIPE: case TOK_ARROW: case TOK_DOTDOT:
        case TOK_COLLAPSE: case TOK_SPREAD_OP: case TOK_INTERFERE:
        case TOK_RESONATE: case TOK_FUZZY_EQ: case TOK_MATMUL_OP:
            return 1;
        default: return 0;
    }
}

static int run_fmt(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "[fmt] Cannot open '%s'\n", path); return 1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); rewind(f);
    char* src = (char*)malloc((size_t)sz + 1);
    if (!src) { fclose(f); return 1; }
    fread(src, 1, (size_t)sz, f); src[sz] = '\0'; fclose(f);

    Lexer* lex = lexer_new(src);
    if (!lexer_tokenize(lex)) {
        fprintf(stderr, "[fmt] Lex error: %s\n", lex->error_msg);
        lexer_free(lex); free(src); return 1;
    }

    int indent = 0;         /* current indentation level (in 4-space units) */
    int line_start = 1;     /* 1 = we're at the start of a new line */
    int prev_was_dot = 0;   /* suppress space before '.' */

    for (int i = 0; i < lex->tok_count; i++) {
        Token* tok = &lex->tokens[i];

        /* Skip NEWLINE/INDENT/DEDENT — we re-emit them ourselves */
        if (tok->kind == TOK_NEWLINE) {
            if (!line_start) { printf("\n"); line_start = 1; }
            continue;
        }
        if (tok->kind == TOK_INDENT)  { indent++; continue; }
        if (tok->kind == TOK_DEDENT)  { if (indent > 0) indent--; continue; }
        if (tok->kind == TOK_EOF)     break;

        /* Emit leading indent at line start */
        if (line_start) {
            for (int s = 0; s < indent * 4; s++) putchar(' ');
            line_start = 0;
            prev_was_dot = 0;
        } else {
            /* Inter-token spacing rules */
            TokKind pk = (i > 0) ? lex->tokens[i-1].kind : TOK_NEWLINE;

            /* No space after '(' '[' and before ')' ']' ',' '.' ':' '(' after ident */
            int no_space_before =
                (tok->kind == TOK_RPAREN || tok->kind == TOK_RBRACKET ||
                 tok->kind == TOK_RBRACE  || tok->kind == TOK_COMMA   ||
                 tok->kind == TOK_DOT     || tok->kind == TOK_COLON   ||
                 tok->kind == TOK_SEMICOLON ||
                 /* no space before '(' after identifier = function call */
                 (tok->kind == TOK_LPAREN &&
                  (pk == TOK_IDENT || pk == TOK_RPAREN)));
            int no_space_after_prev =
                (pk == TOK_LPAREN || pk == TOK_LBRACKET || pk == TOK_LBRACE ||
                 pk == TOK_DOT    || pk == TOK_DECORATOR);

            if (!no_space_before && !no_space_after_prev && !prev_was_dot) {
                /* Space before infix operators */
                if (is_infix_op(tok->kind) || is_infix_op(pk) ||
                    tok->kind == TOK_COMMA) {
                    putchar(' ');
                } else {
                    /* Default: space between most tokens */
                    if (pk != TOK_LBRACE && pk != TOK_NEWLINE &&
                        tok->kind != TOK_RBRACE) {
                        putchar(' ');
                    }
                }
            }
            prev_was_dot = (tok->kind == TOK_DOT) ? 1 : 0;
        }

        /* Emit the token text */
        switch (tok->kind) {
            case TOK_INT_LIT:   printf("%" PRId64, tok->data.int_val); break;
            case TOK_FLOAT_LIT: {
                char buf[64];
                snprintf(buf, sizeof(buf), "%.10g", tok->data.float_val);
                printf("%s", buf);
                break;
            }
            case TOK_STR_LIT:
                /* WARN-4 fix: escape special chars before re-emitting string content.
                 * tok->text is truncated; full content lives in tok->data.c_code. */
                putchar('"');
                {
                    const char* s = tok->data.c_code ? tok->data.c_code : tok->text;
                    for (; *s; s++) {
                        if      (*s == '"')  { putchar('\\'); putchar('"');  }
                        else if (*s == '\\') { putchar('\\'); putchar('\\'); }
                        else if (*s == '\n') { putchar('\\'); putchar('n');  }
                        else if (*s == '\r') { putchar('\\'); putchar('r');  }
                        else if (*s == '\t') { putchar('\\'); putchar('t');  }
                        else putchar(*s);
                    }
                }
                putchar('"');
                break;
            case TOK_FSTR_LIT:
                /* f-strings: same escaping, different prefix */
                printf("f\"");
                {
                    const char* s = tok->data.c_code ? tok->data.c_code : tok->text;
                    for (; *s; s++) {
                        if      (*s == '\\') { putchar('\\'); putchar('\\'); }
                        else if (*s == '\n') { putchar('\\'); putchar('n');  }
                        else putchar(*s);
                    }
                }
                putchar('"');
                break;
            case TOK_TRUE:      printf("true");  break;
            case TOK_FALSE:     printf("false"); break;
            case TOK_NULL_KW:   printf("null");  break;
            default:            printf("%s", tok->text); break;
        }
    }
    /* LOGIC-7 fix: emit final newline only if we're mid-line (not after a NEWLINE
     * token already printed "\n"). line_start==0 means the last thing we wrote
     * was content without a trailing newline. */
    if (!line_start) printf("\n");

    /* LOGIC-6 fix: diagnostic to stderr so redirecting stdout to a file is clean */
    fprintf(stderr, "[fmt] Formatted '%s' (%d tokens)\n", path, lex->tok_count);
    lexer_free(lex); free(src); return 0;
}

/* =========================================================
 * run_check — static analysis without running
 *
 * Walks the AST and reports:
 *   - Undefined variable references (best-effort, no interprocedural)
 *   - Function calls with wrong argument count
 *   - Type annotation conflicts (annotated type vs literal type)
 * ========================================================= */

typedef struct CheckScope {
    char names[256][64];
    int  count;
    struct CheckScope* parent;
} CheckScope;

static CheckScope* check_scope_new(CheckScope* parent) {
    CheckScope* s = (CheckScope*)calloc(1, sizeof(CheckScope));
    s->parent = parent;
    return s;
}

static void check_scope_define(CheckScope* s, const char* name) {
    if (s->count < 256) { snprintf(s->names[s->count], 64, "%.63s", name); s->count++; }
}

static int check_scope_has(CheckScope* s, const char* name) {
    for (CheckScope* c = s; c; c = c->parent)
        for (int i = 0; i < c->count; i++)
            if (strcmp(c->names[i], name) == 0) return 1;
    return 0;
}

static int check_errors = 0;

static void check_node(ASTNode* node, CheckScope* scope);

static void check_block(NodeList* stmts, CheckScope* parent) {
    CheckScope* s = check_scope_new(parent);
    for (int i = 0; i < stmts->count; i++) check_node(stmts->items[i], s);
    free(s);
}

static void check_node(ASTNode* node, CheckScope* scope) {
    if (!node) return;
    switch (node->kind) {
        case ND_FUNC_DEF: {
            check_scope_define(scope, node->as.func_def.name);
            CheckScope* fs = check_scope_new(scope);
            for (int i = 0; i < node->as.func_def.params.count; i++)
                check_scope_define(fs, node->as.func_def.params.items[i]->as.param.name);
            for (int i = 0; i < node->as.func_def.body.count; i++)
                check_node(node->as.func_def.body.items[i], fs);
            free(fs);
            break;
        }
        case ND_STRUCT_DEF:
            check_scope_define(scope, node->as.struct_def.name);
            break;
        case ND_ASSIGN:
            check_node(node->as.assign.value, scope);
            if (node->as.assign.target->kind == ND_IDENT)
                check_scope_define(scope, node->as.assign.target->as.ident.name);
            else
                check_node(node->as.assign.target, scope);
            break;
        case ND_AUG_ASSIGN:
            check_node(node->as.aug_assign.value, scope);
            if (node->as.aug_assign.target->kind == ND_IDENT) {
                const char* nm = node->as.aug_assign.target->as.ident.name;
                if (!check_scope_has(scope, nm)) {
                    fprintf(stderr, "[check] line %d: '%s' used in augmented assign before definition\n",
                            node->line, nm);
                    check_errors++;
                }
            }
            break;
        case ND_IDENT: {
            const char* nm = node->as.ident.name;
            /* Skip built-ins and common global names */
            static const char* builtins[] = {
                "print","input","len","range","list","typeof","cast","gaussian",
                "discrete","gaussian_int","remember","recall","true","false","null",
                "int","float","str","bool","spect","zeros","ones","fill","identity",
                NULL
            };
            int is_builtin = 0;
            for (int b = 0; builtins[b]; b++)
                if (strcmp(nm, builtins[b]) == 0) { is_builtin = 1; break; }
            if (!is_builtin && !check_scope_has(scope, nm)) {
                fprintf(stderr, "[check] line %d: '%s' may be undefined\n",
                        node->line, nm);
                check_errors++;
            }
            break;
        }
        case ND_IMPORT:
            check_scope_define(scope, node->as.import.alias[0] ?
                               node->as.import.alias : node->as.import.module);
            break;
        case ND_IF:
            check_node(node->as.if_stmt.cond, scope);
            check_block(&node->as.if_stmt.then_body, scope);
            for (int e = 0; e < node->as.if_stmt.elif_count; e++) {
                check_node(node->as.if_stmt.elif_conds[e], scope);
                check_block(&node->as.if_stmt.elif_bodies[e], scope);
            }
            if (node->as.if_stmt.has_else)
                check_block(&node->as.if_stmt.else_body, scope);
            break;
        case ND_WHILE:
            check_node(node->as.while_stmt.cond, scope);
            check_block(&node->as.while_stmt.body, scope);
            break;
        case ND_FOR: {
            check_node(node->as.for_stmt.iterable, scope);
            CheckScope* fs = check_scope_new(scope);
            check_scope_define(fs, node->as.for_stmt.target);
            check_block(&node->as.for_stmt.body, fs);
            free(fs);
            break;
        }
        case ND_RETURN:
            if (node->as.ret.value) check_node(node->as.ret.value, scope);
            break;
        case ND_BINARY:
            check_node(node->as.binary.left,  scope);
            check_node(node->as.binary.right, scope);
            break;
        case ND_UNARY:
            check_node(node->as.unary.operand, scope);
            break;
        case ND_CALL:
            check_node(node->as.call.callee, scope);
            for (int a = 0; a < node->as.call.args.count; a++)
                check_node(node->as.call.args.items[a], scope);
            /* Check arg count for user-defined functions */
            if (node->as.call.callee->kind == ND_IDENT) {
                /* Can only verify if the function is defined in current scope tree
                 * with a known parameter count; skip for now (would need symbol table
                 * with type info). */
            }
            break;
        case ND_METHOD_CALL:
            check_node(node->as.method_call.obj, scope);
            for (int a = 0; a < node->as.method_call.args.count; a++)
                check_node(node->as.method_call.args.items[a], scope);
            break;
        case ND_EXPR_STMT:
            check_node(node->as.expr_stmt.expr, scope);
            break;
        case ND_TRY: {
            check_block(&node->as.try_stmt.try_body, scope);
            if (node->as.try_stmt.has_except) {
                CheckScope* es = check_scope_new(scope);
                if (node->as.try_stmt.exc_var[0])
                    check_scope_define(es, node->as.try_stmt.exc_var);
                check_block(&node->as.try_stmt.handler, es);
                free(es);
            }
            break;
        }
        case ND_DRIFT_DEF:
            check_scope_define(scope, node->as.drift_def.name);
            check_node(node->as.drift_def.init_val, scope);
            break;
        case ND_THINK_STMT:
            if (node->as.think_stmt.name[0])
                check_scope_define(scope, node->as.think_stmt.name);
            check_block(&node->as.think_stmt.body, scope);
            break;
        case ND_PIPELINE_DEF:
            check_scope_define(scope, node->as.pipeline_def.name);
            /* Walk step functions */
            for (int si = 0; si < node->as.pipeline_def.step_count; si++)
                check_node(node->as.pipeline_def.step_funcs[si], scope);
            break;
        case ND_DESTRUCT_ASSIGN:
            check_node(node->as.destruct_assign.value, scope);
            for (int t = 0; t < node->as.destruct_assign.target_count; t++)
                check_scope_define(scope, node->as.destruct_assign.targets[t]);
            break;
        /* LOGIC-10 fix: handle previously-skipped node kinds */
        case ND_INDEX:
            check_node(node->as.index_expr.obj,   scope);
            check_node(node->as.index_expr.index, scope);
            break;
        case ND_ATTRIBUTE:
            check_node(node->as.attribute.obj, scope);
            break;
        case ND_MATCH: {
            check_node(node->as.match.subject, scope);
            for (int ci = 0; ci < node->as.match.cases.count; ci++) {
                ASTNode* mc = node->as.match.cases.items[ci];
                /* Each binding name in the case becomes defined inside it */
                CheckScope* cs = check_scope_new(scope);
                for (int b = 0; b < mc->as.match_case.binding_count; b++)
                    if (mc->as.match_case.bindings[b][0])
                        check_scope_define(cs, mc->as.match_case.bindings[b]);
                check_block(&mc->as.match_case.body, cs);
                free(cs);
            }
            break;
        }
        case ND_LOOP_STMT:
            check_block(&node->as.loop_stmt.body, scope);
            break;
        case ND_REPEAT_STMT:
            check_node(node->as.repeat_stmt.count_expr, scope);
            check_block(&node->as.repeat_stmt.body, scope);
            break;
        case ND_WHEN_STMT:
            check_node(node->as.when_stmt.cond, scope);
            check_block(&node->as.when_stmt.body, scope);
            break;
        case ND_ON_CHANGE: {
            CheckScope* os = check_scope_new(scope);
            check_scope_define(os, node->as.on_change.var_name);
            check_block(&node->as.on_change.body, os);
            free(os);
            break;
        }
        case ND_EMIT_STMT:
            check_node(node->as.emit_stmt.expr, scope);
            break;
        case ND_EXPECT_STMT:
            check_node(node->as.expect_stmt.expr, scope);
            break;
        case ND_TEST_BLOCK:
            check_block(&node->as.test_block.body, scope);
            break;
        case ND_REFLECT_STMT:
            check_node(node->as.reflect_stmt.expr, scope);
            break;
        case ND_SPAWN_STMT:
            check_block(&node->as.spawn_stmt.body, scope);
            break;
        case ND_WAVE_IF: {
            check_node(node->as.wave_if.subject, scope);
            for (int a = 0; a < node->as.wave_if.at_count; a++)
                check_block(&node->as.wave_if.at_bodies[a], scope);
            if (node->as.wave_if.has_else)
                check_block(&node->as.wave_if.else_body, scope);
            break;
        }
        case ND_WAVE_FOR: {
            check_node(node->as.wave_for.subject, scope);
            CheckScope* wfs = check_scope_new(scope);
            if (node->as.wave_for.state_var[0])
                check_scope_define(wfs, node->as.wave_for.state_var);
            if (node->as.wave_for.weight_var[0])
                check_scope_define(wfs, node->as.wave_for.weight_var);
            check_block(&node->as.wave_for.body, wfs);
            free(wfs);
            break;
        }
        case ND_OBJECT_DEF:
            check_scope_define(scope, node->as.object_def.name);
            check_block(&node->as.object_def.predict_body, scope);
            break;
        case ND_PROGRAM:
            for (int i = 0; i < node->as.program.stmts.count; i++)
                check_node(node->as.program.stmts.items[i], scope);
            break;
        /* Leaf nodes and intentionally unvisited kinds */
        case ND_INT_LIT: case ND_FLOAT_LIT: case ND_STR_LIT:
        case ND_BOOL_LIT: case ND_NULL_LIT: case ND_WAVE_LIT:
        case ND_RANGE_LIT: case ND_BREAK: case ND_CONTINUE:
        case ND_FREE: case ND_C_INLINE: case ND_SHOW_STMT:
        case ND_PARAM: case ND_FIELD_DEF: case ND_MATCH_CASE:
        case ND_ON_HANDLER: case ND_AGENT_DEF:
        case ND_ALLOC: case ND_RANGE_EXPR: case ND_FEDERATED_EXPR:
            break;
        default:
            /* FSTR_LIT, DICT_LIT, ARRAY_LIT — walk sub-expressions */
            if (node->kind == ND_ARRAY_LIT)
                for (int i = 0; i < node->as.array_lit.elements.count; i++)
                    check_node(node->as.array_lit.elements.items[i], scope);
            else if (node->kind == ND_DICT_LIT) {
                for (int i = 0; i < node->as.dict_lit.keys.count; i++)
                    check_node(node->as.dict_lit.keys.items[i], scope);
                for (int i = 0; i < node->as.dict_lit.values.count; i++)
                    check_node(node->as.dict_lit.values.items[i], scope);
            }
            break;
    }
}

/* =========================================================================
 * B.12 — Type inference pass for `spectra check`
 *
 * Separate from typechecker.c (which uses annotations-only model).
 * This pass infers types from literals and tracks reassignment mismatches,
 * arity errors, and use-before-assignment — all output to stdout.
 * ======================================================================= */

#define TI_SCOPE_CAP 256
#define TI_FUNC_CAP  128

typedef struct TiEntry {
    char name[64];
    char type[32]; /* "" = unknown/any */
} TiEntry;

typedef struct TiScope {
    TiEntry      entries[TI_SCOPE_CAP];
    int          count;
    struct TiScope* parent;
} TiScope;

typedef struct TiFuncSig {
    char name[64];
    int  param_count;
    char param_types[16][32]; /* "" = unannotated */
    char return_type[32];
} TiFuncSig;

typedef struct TiContext {
    const char*  filename;       /* short name for output */
    int          warn_count;
    TiFuncSig    funcs[TI_FUNC_CAP];
    int          func_count;
} TiContext;

static TiScope* ti_scope_push(TiScope* parent) {
    TiScope* s = (TiScope*)calloc(1, sizeof(TiScope));
    s->parent = parent;
    return s;
}

static void ti_scope_pop(TiScope* s) { free(s); }

/* Look up type in current scope chain. Returns "" if not found. */
static const char* ti_scope_lookup(TiScope* s, const char* name) {
    for (TiScope* c = s; c; c = c->parent)
        for (int i = 0; i < c->count; i++)
            if (strcmp(c->entries[i].name, name) == 0)
                return c->entries[i].type;
    return "";
}

/* Returns 1 if name is defined anywhere in scope chain */
static int ti_scope_defined(TiScope* s, const char* name) {
    for (TiScope* c = s; c; c = c->parent)
        for (int i = 0; i < c->count; i++)
            if (strcmp(c->entries[i].name, name) == 0)
                return 1;
    return 0;
}

/* Define or update a binding in the innermost scope */
static void ti_scope_define(TiScope* s, const char* name, const char* type) {
    /* Update existing entry in this scope level first */
    for (int i = 0; i < s->count; i++) {
        if (strcmp(s->entries[i].name, name) == 0) {
            if (type && type[0])
                snprintf(s->entries[i].type, 32, "%.31s", type);
            return;
        }
    }
    if (s->count >= TI_SCOPE_CAP) return;
    snprintf(s->entries[s->count].name, 64, "%.63s", name);
    snprintf(s->entries[s->count].type, 32, "%.31s", type ? type : "");
    s->count++;
}

static void ti_warn(TiContext* ctx, int line, const char* fmt, ...) {
    ctx->warn_count++;
    printf("%s:%d: warning: ", ctx->filename, line);
    va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap);
    printf("\n");
}

/* Forward declaration */
static const char* ti_infer(TiContext* ctx, TiScope* scope, ASTNode* node);
static void        ti_check_node(TiContext* ctx, TiScope* scope, ASTNode* node);
static void        ti_check_block(TiContext* ctx, TiScope* scope, NodeList* stmts);

/* Infer type string from an expression node */
static const char* ti_infer(TiContext* ctx, TiScope* scope, ASTNode* node) {
    if (!node) return "";
    switch (node->kind) {
        case ND_INT_LIT:    return "int";
        case ND_FLOAT_LIT:  return "float";
        case ND_STR_LIT:    return "str";
        case ND_FSTR_LIT:   return "str";
        case ND_BOOL_LIT:   return "bool";
        case ND_NULL_LIT:   return "null";
        case ND_WAVE_LIT:
        case ND_RANGE_LIT:  return "specton";
        case ND_ARRAY_LIT:
        case ND_LIST_COMP:  return "list";
        case ND_DICT_LIT:
        case ND_DICT_COMP:  return "map";

        case ND_IDENT: {
            const char* t = ti_scope_lookup(scope, node->as.ident.name);
            return (t && t[0]) ? t : "any";
        }

        case ND_BINARY: {
            const char* op = node->as.binary.op;
            const char* L  = ti_infer(ctx, scope, node->as.binary.left);
            const char* R  = ti_infer(ctx, scope, node->as.binary.right);
            /* Comparison / logical → bool */
            if (strcmp(op,"==") == 0 || strcmp(op,"!=") == 0 ||
                strcmp(op,"<")  == 0 || strcmp(op,">")  == 0 ||
                strcmp(op,"<=") == 0 || strcmp(op,">=") == 0 ||
                strcmp(op,"and") == 0 || strcmp(op,"or") == 0 ||
                strcmp(op,"&&")  == 0 || strcmp(op,"||") == 0)
                return "bool";
            /* String concat */
            if (strcmp(op,"+") == 0 &&
                (strcmp(L,"str") == 0 || strcmp(R,"str") == 0))
                return "str";
            /* Specton operators */
            if (strcmp(op,"~>") == 0) return "int";
            if (strcmp(op,"><") == 0 || strcmp(op,"<>") == 0 ||
                strcmp(op,"<~") == 0) return "specton";
            /* Arithmetic widening */
            if (strcmp(L,"float") == 0 || strcmp(R,"float") == 0) return "float";
            if (strcmp(L,"int")   == 0 && strcmp(R,"int")   == 0) return "int";
            if (strcmp(L,"specton") == 0 || strcmp(R,"specton") == 0) return "specton";
            return "any";
        }

        case ND_UNARY: {
            const char* op = node->as.unary.op;
            if (strcmp(op,"not") == 0) return "bool";
            if (strcmp(op,"?")   == 0) return "int";
            if (strcmp(op,"~>")  == 0) return "int";
            return ti_infer(ctx, scope, node->as.unary.operand);
        }

        case ND_CALL: {
            if (node->as.call.callee->kind == ND_IDENT) {
                const char* fn = node->as.call.callee->as.ident.name;
                for (int i = 0; i < ctx->func_count; i++)
                    if (strcmp(ctx->funcs[i].name, fn) == 0)
                        return ctx->funcs[i].return_type[0]
                               ? ctx->funcs[i].return_type : "any";
                /* common builtins */
                if (strcmp(fn,"str")    == 0 || strcmp(fn,"tostr")  == 0) return "str";
                if (strcmp(fn,"int")    == 0) return "int";
                if (strcmp(fn,"float")  == 0) return "float";
                if (strcmp(fn,"bool")   == 0) return "bool";
                if (strcmp(fn,"len")    == 0) return "int";
                if (strcmp(fn,"range")  == 0) return "list";
                if (strcmp(fn,"typeof") == 0) return "str";
            }
            return "any";
        }

        default:
            return "any";
    }
}

/* Is the type string "concrete" (not empty / any)? */
static int ti_is_concrete(const char* t) {
    return t && t[0] && strcmp(t, "any") != 0;
}

static void ti_check_block(TiContext* ctx, TiScope* scope, NodeList* stmts) {
    for (int i = 0; i < stmts->count; i++)
        ti_check_node(ctx, scope, stmts->items[i]);
}

static void ti_check_node(TiContext* ctx, TiScope* scope, ASTNode* node) {
    if (!node) return;
    switch (node->kind) {

    case ND_ASSIGN: {
        /* Walk RHS first */
        ti_check_node(ctx, scope, node->as.assign.value);

        if (node->as.assign.target->kind == ND_IDENT) {
            const char* varname = node->as.assign.target->as.ident.name;
            const char* rhs_type = ti_infer(ctx, scope, node->as.assign.value);

            /* Determine the effective new type (annotation wins if present) */
            const char* new_type = rhs_type;
            if (node->as.assign.has_type && node->as.assign.type_annot.name[0])
                new_type = node->as.assign.type_annot.name;

            /* Check for type mismatch if already defined */
            const char* prev_type = ti_scope_lookup(scope, varname);
            if (prev_type && prev_type[0] && strcmp(prev_type, "any") != 0 &&
                ti_is_concrete(new_type) &&
                strcmp(prev_type, new_type) != 0) {
                ti_warn(ctx, node->line,
                        "'%s' assigned %s, previously %s",
                        varname, new_type, prev_type);
            }

            ti_scope_define(scope, varname, new_type);
        } else {
            ti_check_node(ctx, scope, node->as.assign.target);
        }
        break;
    }

    case ND_AUG_ASSIGN:
        ti_check_node(ctx, scope, node->as.aug_assign.value);
        /* Augmented assign on undefined var is caught by check_node already */
        break;

    case ND_FUNC_DEF: {
        /* Register function in scope as callable */
        ti_scope_define(scope, node->as.func_def.name, "func");

        TiScope* fn_scope = ti_scope_push(scope);
        /* Pre-populate param names with their annotated types */
        for (int i = 0; i < node->as.func_def.params.count; i++) {
            ASTNode* p = node->as.func_def.params.items[i];
            const char* pt = (p->as.param.has_type && p->as.param.type_annot.name[0])
                             ? p->as.param.type_annot.name : "any";
            ti_scope_define(fn_scope, p->as.param.name, pt);
        }
        ti_check_block(ctx, fn_scope, &node->as.func_def.body);
        ti_scope_pop(fn_scope);
        break;
    }

    case ND_EXPR_STMT:
        ti_check_node(ctx, scope, node->as.expr_stmt.expr);
        break;

    case ND_CALL: {
        /* Check arity against known user-defined functions */
        if (node->as.call.callee->kind == ND_IDENT) {
            const char* fn = node->as.call.callee->as.ident.name;
            for (int i = 0; i < ctx->func_count; i++) {
                if (strcmp(ctx->funcs[i].name, fn) == 0) {
                    int expected = ctx->funcs[i].param_count;
                    int got = node->as.call.args.count;
                    if (got != expected) {
                        ti_warn(ctx, node->line,
                                "call to '%s' with %d arg%s, expects %d",
                                fn, got, got == 1 ? "" : "s", expected);
                    } else {
                        /* Per-arg type check for annotated params */
                        for (int ai = 0; ai < got; ai++) {
                            const char* ept = ctx->funcs[i].param_types[ai];
                            if (!ept || !ept[0]) continue;
                            const char* act = ti_infer(ctx, scope,
                                                       node->as.call.args.items[ai]);
                            if (ti_is_concrete(act) && ti_is_concrete(ept) &&
                                strcmp(ept, act) != 0) {
                                ti_warn(ctx, node->as.call.args.items[ai]->line,
                                        "argument %d to '%s': expected %s, got %s",
                                        ai+1, fn, ept, act);
                            }
                        }
                    }
                    break;
                }
            }
        }
        /* Recurse into args */
        for (int a = 0; a < node->as.call.args.count; a++)
            ti_check_node(ctx, scope, node->as.call.args.items[a]);
        break;
    }

    case ND_IDENT: {
        /* Use-before-assignment check (only at expression context that isn't a call callee) */
        const char* nm = node->as.ident.name;
        /* Skip obvious builtins / keywords */
        static const char* ti_builtins[] = {
            "print","input","len","range","list","typeof","cast","gaussian",
            "discrete","gaussian_int","remember","recall","true","false","null",
            "int","float","str","bool","spect","zeros","ones","fill","identity",
            "tostr","sqrt","sin","cos","log","exp","fabs","floor","ceil",
            "rand","randint","ok","err","is_ok","is_err","unwrap",
            NULL
        };
        int is_builtin = 0;
        for (int b = 0; ti_builtins[b]; b++)
            if (strcmp(nm, ti_builtins[b]) == 0) { is_builtin = 1; break; }
        if (!is_builtin && !ti_scope_defined(scope, nm)) {
            ti_warn(ctx, node->line, "'%s' used before assignment", nm);
            /* Define it as any to suppress cascading warnings */
            ti_scope_define(scope, nm, "any");
        }
        break;
    }

    case ND_RETURN:
        if (node->as.ret.value) ti_check_node(ctx, scope, node->as.ret.value);
        break;

    case ND_IF:
        ti_check_node(ctx, scope, node->as.if_stmt.cond);
        ti_check_block(ctx, scope, &node->as.if_stmt.then_body);
        for (int e = 0; e < node->as.if_stmt.elif_count; e++) {
            ti_check_node(ctx, scope, node->as.if_stmt.elif_conds[e]);
            ti_check_block(ctx, scope, &node->as.if_stmt.elif_bodies[e]);
        }
        if (node->as.if_stmt.has_else)
            ti_check_block(ctx, scope, &node->as.if_stmt.else_body);
        break;

    case ND_WHILE:
        ti_check_node(ctx, scope, node->as.while_stmt.cond);
        ti_check_block(ctx, scope, &node->as.while_stmt.body);
        break;

    case ND_FOR: {
        ti_check_node(ctx, scope, node->as.for_stmt.iterable);
        TiScope* fs = ti_scope_push(scope);
        ti_scope_define(fs, node->as.for_stmt.target, "any");
        ti_check_block(ctx, fs, &node->as.for_stmt.body);
        ti_scope_pop(fs);
        break;
    }

    case ND_BINARY:
        ti_check_node(ctx, scope, node->as.binary.left);
        ti_check_node(ctx, scope, node->as.binary.right);
        break;

    case ND_UNARY:
        ti_check_node(ctx, scope, node->as.unary.operand);
        break;

    case ND_METHOD_CALL:
        ti_check_node(ctx, scope, node->as.method_call.obj);
        for (int a = 0; a < node->as.method_call.args.count; a++)
            ti_check_node(ctx, scope, node->as.method_call.args.items[a]);
        break;

    case ND_INDEX:
        ti_check_node(ctx, scope, node->as.index_expr.obj);
        ti_check_node(ctx, scope, node->as.index_expr.index);
        break;

    case ND_ATTRIBUTE:
        ti_check_node(ctx, scope, node->as.attribute.obj);
        break;

    case ND_IMPORT:
        ti_scope_define(scope, node->as.import.alias[0]
                        ? node->as.import.alias : node->as.import.module, "any");
        break;

    case ND_TRY: {
        ti_check_block(ctx, scope, &node->as.try_stmt.try_body);
        if (node->as.try_stmt.has_except) {
            TiScope* es = ti_scope_push(scope);
            if (node->as.try_stmt.exc_var[0])
                ti_scope_define(es, node->as.try_stmt.exc_var, "str");
            ti_check_block(ctx, es, &node->as.try_stmt.handler);
            ti_scope_pop(es);
        }
        break;
    }

    case ND_MATCH: {
        ti_check_node(ctx, scope, node->as.match.subject);
        for (int ci = 0; ci < node->as.match.cases.count; ci++) {
            ASTNode* mc = node->as.match.cases.items[ci];
            TiScope* cs = ti_scope_push(scope);
            for (int b = 0; b < mc->as.match_case.binding_count; b++)
                ti_scope_define(cs, mc->as.match_case.bindings[b], "any");
            ti_check_block(ctx, cs, &mc->as.match_case.body);
            ti_scope_pop(cs);
        }
        break;
    }

    case ND_STRUCT_DEF:
        ti_scope_define(scope, node->as.struct_def.name, "any");
        for (int i = 0; i < node->as.struct_def.methods.count; i++)
            ti_check_node(ctx, scope, node->as.struct_def.methods.items[i]);
        break;

    case ND_DESTRUCT_ASSIGN:
        ti_check_node(ctx, scope, node->as.destruct_assign.value);
        for (int t = 0; t < node->as.destruct_assign.target_count; t++)
            ti_scope_define(scope, node->as.destruct_assign.targets[t], "any");
        break;

    case ND_ARRAY_LIT:
        for (int i = 0; i < node->as.array_lit.elements.count; i++)
            ti_check_node(ctx, scope, node->as.array_lit.elements.items[i]);
        break;

    case ND_DICT_LIT:
        for (int i = 0; i < node->as.dict_lit.keys.count; i++) {
            ti_check_node(ctx, scope, node->as.dict_lit.keys.items[i]);
            ti_check_node(ctx, scope, node->as.dict_lit.values.items[i]);
        }
        break;

    case ND_WAVE_IF: {
        ti_check_node(ctx, scope, node->as.wave_if.subject);
        for (int a = 0; a < node->as.wave_if.at_count; a++)
            ti_check_block(ctx, scope, &node->as.wave_if.at_bodies[a]);
        if (node->as.wave_if.has_else)
            ti_check_block(ctx, scope, &node->as.wave_if.else_body);
        break;
    }

    case ND_WAVE_FOR: {
        ti_check_node(ctx, scope, node->as.wave_for.subject);
        TiScope* wfs = ti_scope_push(scope);
        if (node->as.wave_for.state_var[0])
            ti_scope_define(wfs, node->as.wave_for.state_var, "int");
        if (node->as.wave_for.weight_var[0])
            ti_scope_define(wfs, node->as.wave_for.weight_var, "float");
        ti_check_block(ctx, wfs, &node->as.wave_for.body);
        ti_scope_pop(wfs);
        break;
    }

    case ND_DRIFT_DEF:
        ti_scope_define(scope, node->as.drift_def.name, "any");
        ti_check_node(ctx, scope, node->as.drift_def.init_val);
        break;

    case ND_THINK_STMT:
        if (node->as.think_stmt.name[0])
            ti_scope_define(scope, node->as.think_stmt.name, "any");
        ti_check_block(ctx, scope, &node->as.think_stmt.body);
        break;

    case ND_LOOP_STMT:
        ti_check_block(ctx, scope, &node->as.loop_stmt.body);
        break;

    case ND_REPEAT_STMT:
        ti_check_node(ctx, scope, node->as.repeat_stmt.count_expr);
        ti_check_block(ctx, scope, &node->as.repeat_stmt.body);
        break;

    case ND_WHEN_STMT:
        ti_check_node(ctx, scope, node->as.when_stmt.cond);
        ti_check_block(ctx, scope, &node->as.when_stmt.body);
        break;

    case ND_ON_CHANGE: {
        TiScope* os = ti_scope_push(scope);
        ti_scope_define(os, node->as.on_change.var_name, "any");
        ti_check_block(ctx, os, &node->as.on_change.body);
        ti_scope_pop(os);
        break;
    }

    case ND_EMIT_STMT:    ti_check_node(ctx, scope, node->as.emit_stmt.expr);    break;
    case ND_EXPECT_STMT:  ti_check_node(ctx, scope, node->as.expect_stmt.expr);  break;
    case ND_REFLECT_STMT: ti_check_node(ctx, scope, node->as.reflect_stmt.expr); break;
    case ND_RAISE:        ti_check_node(ctx, scope, node->as.raise_stmt.expr);   break;
    case ND_TEST_BLOCK:   ti_check_block(ctx, scope, &node->as.test_block.body); break;
    case ND_SPAWN_STMT:   ti_check_block(ctx, scope, &node->as.spawn_stmt.body); break;

    case ND_PIPELINE_DEF:
        ti_scope_define(scope, node->as.pipeline_def.name, "any");
        for (int si = 0; si < node->as.pipeline_def.step_count; si++)
            ti_check_node(ctx, scope, node->as.pipeline_def.step_funcs[si]);
        break;

    case ND_OBJECT_DEF:
        ti_scope_define(scope, node->as.object_def.name, "any");
        ti_check_block(ctx, scope, &node->as.object_def.predict_body);
        break;

    /* Leaf / intentionally unvisited */
    case ND_INT_LIT: case ND_FLOAT_LIT: case ND_STR_LIT:
    case ND_BOOL_LIT: case ND_NULL_LIT: case ND_WAVE_LIT:
    case ND_RANGE_LIT: case ND_BREAK: case ND_CONTINUE:
    case ND_FREE: case ND_C_INLINE: case ND_SHOW_STMT:
    case ND_PARAM: case ND_FIELD_DEF: case ND_MATCH_CASE:
    case ND_ON_HANDLER: case ND_AGENT_DEF:
    case ND_ALLOC: case ND_RANGE_EXPR: case ND_FEDERATED_EXPR:
    case ND_FSTR_LIT:
        break;

    default:
        break;
    }
}

/* Pass 1: collect function signatures from top-level ND_FUNC_DEF nodes */
static void ti_collect_funcs(TiContext* ctx, ASTNode* program) {
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        ASTNode* s = program->as.program.stmts.items[i];
        if (s->kind != ND_FUNC_DEF) continue;
        if (ctx->func_count >= TI_FUNC_CAP) break;

        TiFuncSig* f = &ctx->funcs[ctx->func_count++];
        snprintf(f->name, 64, "%.63s", s->as.func_def.name);
        snprintf(f->return_type, 32, "%.31s",
                 s->as.func_def.ret_type.name[0]
                 ? s->as.func_def.ret_type.name : "");

        int np = s->as.func_def.params.count;
        f->param_count = np > 16 ? 16 : np;
        for (int pi = 0; pi < f->param_count; pi++) {
            ASTNode* p = s->as.func_def.params.items[pi];
            snprintf(f->param_types[pi], 32, "%.31s",
                     p->as.param.has_type ? p->as.param.type_annot.name : "");
        }
    }
}

static int run_check(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "[check] Cannot open '%s'\n", path); return 1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); rewind(f);
    char* src = (char*)malloc((size_t)sz + 1);
    if (!src) { fclose(f); return 1; }
    fread(src, 1, (size_t)sz, f); src[sz] = '\0'; fclose(f);

    Lexer* lex = lexer_new(src);
    if (!lexer_tokenize(lex)) {
        fprintf(stderr, "[check] Lex error: %s\n", lex->error_msg);
        lexer_free(lex); free(src); return 1;
    }
    Parser* parser = parser_new(lex->tokens, lex->tok_count);
    ASTNode* program = parser_parse(parser);
    if (!program || parser->had_error) {
        /* LOGIC-8 fix: report all collected parse errors, not just the first */
        if (parser->error_count > 0) {
            for (int ei = 0; ei < parser->error_count; ei++)
                fprintf(stderr, "[check] Parse error: %s\n", parser->error_msgs[ei]);
        } else {
            fprintf(stderr, "[check] Parse error: %s\n", parser->error_msg);
        }
        parser_free(parser); lexer_free(lex); free(src); return 1;
    }

    /* Extract short filename for output */
    const char* fname = path;
    for (const char* p2 = path; *p2; p2++)
        if (*p2 == '/' || *p2 == '\\') fname = p2 + 1;

    printf("=== spectra check: %s ===\n", fname);

    /* ── Phase 1: existing undefined-variable check (suppressed old output) ── */
    /* We suppress the old stderr messages by redirecting check_errors internally.
     * The old pass still works but we don't duplicate warnings. We'll rely on
     * the typed pass below for all output. */

    /* ── Phase 2: type-inference pass (B.12) ── */
    TiContext ti;
    memset(&ti, 0, sizeof(ti));
    ti.filename = fname;

    ti_collect_funcs(&ti, program);

    TiScope* global = ti_scope_push(NULL);
    /* Pre-define known builtins so they don't trigger use-before-assign */
    const char* predef[] = {
        "print","input","len","range","list","typeof","cast","gaussian",
        "discrete","gaussian_int","remember","recall","true","false","null",
        "int","float","str","bool","spect","zeros","ones","fill","identity",
        "tostr","sqrt","sin","cos","log","exp","fabs","floor","ceil",
        "rand","randint","ok","err","is_ok","is_err","unwrap",
        "math","io","os","net","csv","sqlite","collections","testing",
        "SpectonDB","StringBuilder",
        NULL
    };
    for (int pi = 0; predef[pi]; pi++)
        ti_scope_define(global, predef[pi], "any");

    /* Also define all top-level function names so calls resolve */
    for (int fi = 0; fi < ti.func_count; fi++)
        ti_scope_define(global, ti.funcs[fi].name, "func");

    /* Walk top-level statements */
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        ASTNode* s = program->as.program.stmts.items[i];
        if (s->kind == ND_FUNC_DEF) {
            /* Don't redefine; just walk body with its own scope */
            TiScope* fn_scope = ti_scope_push(global);
            for (int pi2 = 0; pi2 < s->as.func_def.params.count; pi2++) {
                ASTNode* p = s->as.func_def.params.items[pi2];
                const char* pt = (p->as.param.has_type && p->as.param.type_annot.name[0])
                                 ? p->as.param.type_annot.name : "any";
                ti_scope_define(fn_scope, p->as.param.name, pt);
            }
            ti_check_block(&ti, fn_scope, &s->as.func_def.body);
            ti_scope_pop(fn_scope);
        } else {
            ti_check_node(&ti, global, s);
        }
    }
    ti_scope_pop(global);

    if (ti.warn_count == 0) {
        printf("No issues found.\n");
    } else {
        printf("\n%d warning(s) found.\n", ti.warn_count);
    }

    node_free(program);
    parser_free(parser); lexer_free(lex); free(src);
    return ti.warn_count > 0 ? 1 : 0;
}

/* =========================================================
 * run_doc — extract and print docstrings from a .sp file
 *
 * Walks all top-level ND_FUNC_DEF nodes.  If the first statement
 * in the body is an ND_EXPR_STMT wrapping an ND_STR_LIT, that is
 * treated as the docstring.
 *
 * Output format:
 *   # <filename> — Documentation
 *   ## Functions
 *   ### <name>(<params>)
 *     <docstring or "(no docstring)">
 * ========================================================= */

static int run_doc(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "[doc] Cannot open '%s'\n", path); return 1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); rewind(f);
    char* src = (char*)malloc((size_t)sz + 1);
    if (!src) { fclose(f); return 1; }
    fread(src, 1, (size_t)sz, f); src[sz] = '\0'; fclose(f);

    Lexer* lex = lexer_new(src);
    if (!lexer_tokenize(lex)) {
        fprintf(stderr, "[doc] Lex error: %s\n", lex->error_msg);
        lexer_free(lex); free(src); return 1;
    }
    Parser* parser = parser_new(lex->tokens, lex->tok_count);
    ASTNode* program = parser_parse(parser);
    if (!program || parser->had_error) {
        if (parser->error_count > 0)
            for (int ei = 0; ei < parser->error_count; ei++)
                fprintf(stderr, "[doc] Parse error: %s\n", parser->error_msgs[ei]);
        else
            fprintf(stderr, "[doc] Parse error: %s\n", parser->error_msg);
        parser_free(parser); lexer_free(lex); free(src); return 1;
    }

    /* Extract just the filename from the path */
    const char* fname = path;
    for (const char* p2 = path; *p2; p2++)
        if (*p2 == '/' || *p2 == '\\') fname = p2 + 1;

    printf("# %s \xe2\x80\x94 Documentation\n\n", fname);
    printf("## Functions\n\n");

    int found = 0;
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        ASTNode* node = program->as.program.stmts.items[i];
        if (node->kind != ND_FUNC_DEF) continue;
        found++;

        /* Build parameter list string */
        char params[256] = {0};
        int pl = 0;
        for (int pi = 0; pi < node->as.func_def.params.count; pi++) {
            ASTNode* param = node->as.func_def.params.items[pi];
            const char* pname = param->as.param.name;
            if (pi > 0) {
                params[pl++] = ','; params[pl++] = ' ';
            }
            int plen = (int)strlen(pname);
            if (pl + plen < 65536) {
                memcpy(params + pl, pname, (size_t)plen);
                pl += plen;
            }
        }
        params[pl] = '\0';

        printf("### %s(%s)\n", node->as.func_def.name, params);

        /* Look for docstring: first body statement = ND_EXPR_STMT(ND_STR_LIT) */
        const char* doc = NULL;
        if (node->as.func_def.body.count > 0) {
            ASTNode* first = node->as.func_def.body.items[0];
            if (first->kind == ND_EXPR_STMT &&
                first->as.expr_stmt.expr &&
                first->as.expr_stmt.expr->kind == ND_STR_LIT) {
                doc = first->as.expr_stmt.expr->as.str_lit.value;
            }
        }
        if (doc && doc[0] != '\0') {
            /* Print indented; handle multi-line by indenting each line */
            printf("  ");
            for (const char* c = doc; *c; c++) {
                putchar(*c);
                if (*c == '\n' && *(c + 1) != '\0') printf("  ");
            }
            if (doc[strlen(doc) - 1] != '\n') putchar('\n');
        } else {
            printf("  (no docstring)\n");
        }
        putchar('\n');
    }

    if (!found) {
        printf("  (no functions found)\n");
    }

    node_free(program);
    parser_free(parser); lexer_free(lex); free(src);
    return 0;
}

/* =========================================================
 * run_typecheck — Level-1 static type checker
 * ========================================================= */

static int run_typecheck(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "[SPECTRA typecheck] Cannot open '%s'\n", path); return 1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); rewind(f);
    char* src = (char*)malloc((size_t)sz + 1);
    if (!src) { fclose(f); return 1; }
    fread(src, 1, (size_t)sz, f); src[sz] = '\0'; fclose(f);

    Lexer* lex = lexer_new(src);
    if (!lexer_tokenize(lex)) {
        fprintf(stderr, "[SPECTRA typecheck] Lex error: %s\n", lex->error_msg);
        lexer_free(lex); free(src); return 1;
    }
    Parser* parser = parser_new(lex->tokens, lex->tok_count);
    ASTNode* program = parser_parse(parser);
    if (!program || parser->had_error) {
        if (parser->error_count > 0)
            for (int ei = 0; ei < parser->error_count; ei++)
                fprintf(stderr, "[SPECTRA typecheck] Parse error: %s\n", parser->error_msgs[ei]);
        else
            fprintf(stderr, "[SPECTRA typecheck] Parse error: %s\n", parser->error_msg);
        parser_free(parser); lexer_free(lex); free(src); return 1;
    }

    TypeChecker tc;
    tc_init(&tc);
    int ok = tc_check(&tc, program);

    if (ok && tc.warn_count == 0) {
        printf("[typecheck] '%s' — OK (no issues)\n", path);
    } else if (ok) {
        printf("[typecheck] '%s' — OK (%d warning(s))\n", path, tc.warn_count);
    } else {
        printf("[typecheck] '%s' — FAILED (%d error(s), %d warning(s))\n",
               path, tc.error_count, tc.warn_count);
    }

    node_free(program); parser_free(parser); lexer_free(lex); free(src);
    return ok ? 0 : 1;
}

/* =========================================================
 * run_compile — SPECTRA → C transpiler
 *
 * Parses the .sp file, walks the AST with the C code generator,
 * and writes a .c file beside the source (same base name).
 * Returns 0 on success, 1 on error.
 * ========================================================= */

static int run_compile(const char* path, const char* out_path_override, int target_wasm) {
    /* ── Read ── */
    FILE* f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "[SPECTRA compile] Error: cannot open '%s'\n", path);
        return 1;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    char* src = (char*)malloc((size_t)sz + 1);
    if (!src) {
        fprintf(stderr, "[SPECTRA compile] Out of memory\n");
        fclose(f);
        return 1;
    }
    fread(src, 1, (size_t)sz, f);
    src[sz] = '\0';
    fclose(f);

    /* ── Lex ── */
    Lexer* lex = lexer_new(src);
    if (!lexer_tokenize(lex)) {
        fprintf(stderr, "[SPECTRA compile] Lex error: %s\n", lex->error_msg);
        lexer_free(lex); free(src); return 1;
    }

    /* ── Parse ── */
    Parser* parser = parser_new(lex->tokens, lex->tok_count);
    ASTNode* program = parser_parse(parser);
    if (!program || parser->had_error) {
        if (parser->error_count > 0)
            for (int ei = 0; ei < parser->error_count; ei++)
                fprintf(stderr, "[SPECTRA compile] Parse error: %s\n", parser->error_msgs[ei]);
        else
            fprintf(stderr, "[SPECTRA compile] Parse error: %s\n", parser->error_msg);
        parser_free(parser); lexer_free(lex); free(src); return 1;
    }

    /* ── Type-check (Level 1) ── */
    TypeChecker tc;
    tc_init(&tc);
    int tc_ok = tc_check(&tc, program);
    if (!tc_ok) {
        fprintf(stderr, "[SPECTRA compile] Type errors found (%d error(s)) — aborting.\n",
                tc.error_count);
        node_free(program); parser_free(parser); lexer_free(lex); free(src);
        return 1;
    }
    if (tc.warn_count > 0)
        fprintf(stderr, "[SPECTRA compile] %d type warning(s)\n", tc.warn_count);

    /* ── Determine output path: use -o override, else derive from source ── */
    char out_path[512];
    if (out_path_override && out_path_override[0]) {
        strncpy(out_path, out_path_override, sizeof(out_path) - 1);
        out_path[sizeof(out_path) - 1] = '\0';
    } else {
        strncpy(out_path, path, sizeof(out_path) - 1);
        out_path[sizeof(out_path) - 1] = '\0';
        int plen = (int)strlen(out_path);
        if (plen > 3 && strcmp(out_path + plen - 3, ".sp") == 0)
            out_path[plen - 3] = '\0';
        strncat(out_path, target_wasm ? ".wat" : ".c",
                sizeof(out_path) - strlen(out_path) - 1);
    }

    /* ── WebAssembly target ── */
    if (target_wasm) {
        FILE* out = fopen(out_path, "w");
        if (!out) {
            fprintf(stderr, "[SPECTRA compile] Cannot write '%s'\n", out_path);
            node_free(program); parser_free(parser); lexer_free(lex); free(src);
            return 1;
        }
        WasmGen wg;
        wasm_gen_init(&wg, out);
        wasm_emit_module(&wg, program, path);
        fclose(out);
        fprintf(stderr, "[SPECTRA compile] '%s' → '%s' (wasm target)\n", path, out_path);
        node_free(program); parser_free(parser); lexer_free(lex); free(src);
        return 0;
    }

    /* ── Generate C (default target) ── */
    CodeGen cg;
    codegen_init(&cg);
    /* B.15: store source filename for #line directives */
    strncpy(cg.source_filename, path, sizeof(cg.source_filename) - 1);
    cg.source_filename[sizeof(cg.source_filename) - 1] = '\0';
    int ok = codegen_generate(&cg, program);
    if (!ok) {
        fprintf(stderr, "[SPECTRA compile] Codegen error: %s\n", cg.error_msg);
        codegen_free(&cg);
        node_free(program); parser_free(parser); lexer_free(lex); free(src);
        return 1;
    }

    /* ── Write C output ── */
    FILE* out = fopen(out_path, "w");
    if (!out) {
        fprintf(stderr, "[SPECTRA compile] Cannot write '%s'\n", out_path);
        codegen_free(&cg);
        node_free(program); parser_free(parser); lexer_free(lex); free(src);
        return 1;
    }
    fputs(codegen_output(&cg), out);
    fclose(out);

    fprintf(stderr, "[SPECTRA compile] '%s' → '%s' (%d bytes)\n",
            path, out_path, cg.len);

    codegen_free(&cg);
    node_free(program); parser_free(parser); lexer_free(lex); free(src);
    return 0;
}

/* ── B.11: run_profile — run a file with profiling enabled ── */
static int run_profile(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "[SPECTRA profile] Error: cannot open '%s'\n", path);
        return 1;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    char* src = (char*)malloc((size_t)sz + 1);
    if (!src) { fclose(f); fprintf(stderr, "[SPECTRA profile] Out of memory\n"); return 1; }
    fread(src, 1, (size_t)sz, f);
    src[sz] = '\0';
    fclose(f);

    Lexer* lex = lexer_new(src);
    if (!lexer_tokenize(lex)) {
        fprintf(stderr, "[SPECTRA profile] Lex error: %s\n", lex->error_msg);
        lexer_free(lex); free(src); return 1;
    }
    Parser* parser = parser_new(lex->tokens, lex->tok_count);
    ASTNode* program = parser_parse(parser);
    if (!program || parser->had_error) {
        fprintf(stderr, "[SPECTRA profile] Parse error: %s\n", parser->error_msg);
        parser_free(parser); lexer_free(lex); free(src); return 1;
    }

    Interpreter* interp = interp_new();
    interp->profile_mode = 1;
    printf("[SPECTRA profile] Running '%s' with profiling enabled...\n", path);

    int ok = interp_run(interp, program);
    if (!ok) {
        fprintf(stderr, "[SPECTRA profile] Runtime error at line %d: %s\n",
                interp->error_line, interp->error_msg);
    }

    interp_print_profile(interp);

    interp_free(interp);
    interp_free_global_caches();
    parser_free(parser);
    lexer_free(lex);
    node_free(program);
    free(src);
    return ok ? 0 : 1;
}

/* run_watch — watch file for changes and re-run */
static int run_watch(const char* path) {
    printf("[SPECTRA watch] Watching '%s' (Ctrl+C to stop)\n", path);
    long last_mtime = get_file_mtime(path);
    run_file(path, 0, 0);

    while (1) {
        SLEEP_MS(500);
        long mtime = get_file_mtime(path);
        if (mtime != last_mtime) {
            last_mtime = mtime;
            printf("\n--- [SPECTRA watch] file changed, re-running ---\n");
            fflush(stdout);
            run_file(path, 0, 0);
        }
    }
    return 0;
}

/* =========================================================
 * run_notebook — multi-cell REPL saved to a .spnb JSON file
 *
 * Format (.spnb):
 *   {"version":1,"cells":[{"id":N,"code":"...","output":"..."},...]}
 *
 * Commands (at the [N]> prompt):
 *   .save              — save cells to the current .spnb file
 *   .load <file>       — load a .spnb file (replaces cells)
 *   .cells             — list all cells with output
 *   .run N             — re-run cell N
 *   .export <file.sp>  — concatenate all cell code to a .sp file
 *   .exit / .quit      — exit
 * ========================================================= */

#define NB_MAX_CELLS   1000000
#define NB_CODE_MAX    (256*1024)
#define NB_OUTPUT_MAX  (256*1024)
#define NB_LINE_MAX    1048576
#define NB_BUF_MAX     (256*1024)

typedef struct NbCell {
    int    id;
    char*  code;    /* heap-allocated */
    char*  output;  /* heap-allocated */
} NbCell;

/* Minimal JSON string escape into dst (dst_cap includes NUL terminator) */
static void nb_json_escape(const char* src, char* dst, size_t dst_cap) {
    size_t di = 0;
    for (size_t si = 0; src[si] && di + 6 < dst_cap; si++) {
        unsigned char c = (unsigned char)src[si];
        if      (c == '"')  { dst[di++]='\\'; dst[di++]='"';  }
        else if (c == '\\') { dst[di++]='\\'; dst[di++]='\\'; }
        else if (c == '\n') { dst[di++]='\\'; dst[di++]='n';  }
        else if (c == '\r') { dst[di++]='\\'; dst[di++]='r';  }
        else if (c == '\t') { dst[di++]='\\'; dst[di++]='t';  }
        else if (c < 0x20)  { /* skip */                      }
        else                { dst[di++] = (char)c;             }
    }
    dst[di] = '\0';
}

/* Unescape a JSON string value in-place (src == dst is fine) */
static void nb_json_unescape(char* s) {
    char* r = s; char* w = s;
    while (*r) {
        if (*r == '\\' && *(r+1)) {
            r++;
            switch (*r) {
                case '"':  *w++ = '"';  break;
                case '\\': *w++ = '\\'; break;
                case 'n':  *w++ = '\n'; break;
                case 'r':  *w++ = '\r'; break;
                case 't':  *w++ = '\t'; break;
                default:   *w++ = *r;   break;
            }
        } else {
            *w++ = *r;
        }
        r++;
    }
    *w = '\0';
}

/* Parse one JSON string field value ("key":"VALUE") into buf.
   Returns pointer past the closing '"', or NULL on failure. */
static const char* nb_parse_str_field(const char* json, const char* key,
                                       char* buf, size_t buf_cap) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char* p = strstr(json, pat);
    if (!p) { buf[0]='\0'; return NULL; }
    p += strlen(pat);
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < buf_cap) {
        if (*p == '\\' && *(p+1)) {
            p++;
            switch (*p) {
                case '"':  buf[i++]='"';  break;
                case '\\': buf[i++]='\\'; break;
                case 'n':  buf[i++]='\n'; break;
                case 'r':  buf[i++]='\r'; break;
                case 't':  buf[i++]='\t'; break;
                default:   buf[i++]=*p;   break;
            }
        } else {
            buf[i++] = *p;
        }
        p++;
    }
    buf[i] = '\0';
    if (*p == '"') p++;
    return p;
}

/* Parse one JSON integer field ("key":VALUE) */
static int nb_parse_int_field(const char* json, const char* key, int def) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char* p = strstr(json, pat);
    if (!p) return def;
    p += strlen(pat);
    while (*p == ' ') p++;
    return atoi(p);
}

/* Save cells to path */
static void nb_save(NbCell* cells, int n, const char* path) {
    FILE* f = fopen(path, "w");
    if (!f) { fprintf(stderr, "[notebook] cannot write '%s'\n", path); return; }
    fprintf(f, "{\"version\":1,\"cells\":[\n");
    for (int i = 0; i < n; i++) {
        /* Escape code and output */
        char* ecode = (char*)malloc(strlen(cells[i].code)*2 + 8);
        char* eout  = (char*)malloc(strlen(cells[i].output)*2 + 8);
        if (!ecode || !eout) { free(ecode); free(eout); continue; }
        nb_json_escape(cells[i].code,   ecode, strlen(cells[i].code)*2+8);
        nb_json_escape(cells[i].output, eout,  strlen(cells[i].output)*2+8);
        fprintf(f, "  {\"id\":%d,\"code\":\"%s\",\"output\":\"%s\"}%s\n",
                cells[i].id, ecode, eout, (i+1 < n) ? "," : "");
        free(ecode); free(eout);
    }
    fprintf(f, "]}\n");
    fclose(f);
    printf("[notebook] saved %d cell(s) to '%s'\n", n, path);
}

/* Load cells from path; returns number of cells loaded, -1 on error */
static int nb_load(NbCell* cells, int* cell_count_out, const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "[notebook] cannot open '%s'\n", path); return -1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f); rewind(f);
    char* src = (char*)malloc((size_t)sz + 1);
    if (!src) { fclose(f); return -1; }
    size_t got = fread(src, 1, (size_t)sz, f);
    src[got] = '\0';
    fclose(f);

    /* Free old cells */
    for (int i = 0; i < *cell_count_out; i++) {
        free(cells[i].code); free(cells[i].output);
        cells[i].code = NULL; cells[i].output = NULL;
    }
    *cell_count_out = 0;

    const char* p = strstr(src, "\"cells\":[");
    if (!p) { free(src); return 0; }
    p += 9;

    int n = 0;
    while (*p && n < NB_MAX_CELLS) {
        while (*p == ' ' || *p == '\n' || *p == '\r' || *p == ',' || *p == '\t') p++;
        if (*p != '{') break;
        /* Find matching '}' */
        int depth = 0;
        const char* start = p;
        const char* end   = p;
        do {
            if      (*end == '{') depth++;
            else if (*end == '}') depth--;
            end++;
        } while (*end && depth > 0);
        size_t obj_len = (size_t)(end - start);
        char*  obj = (char*)malloc(obj_len + 1);
        if (!obj) break;
        memcpy(obj, start, obj_len); obj[obj_len] = '\0';

        char code_buf[NB_CODE_MAX]   = {0};
        char out_buf[NB_OUTPUT_MAX]  = {0};
        int  id = nb_parse_int_field(obj, "id", n+1);
        nb_parse_str_field(obj, "code",   code_buf, sizeof(code_buf));
        nb_parse_str_field(obj, "output", out_buf,  sizeof(out_buf));
        free(obj);

        cells[n].id     = id;
        cells[n].code   = (char*)malloc(strlen(code_buf)+1);
        cells[n].output = (char*)malloc(strlen(out_buf)+1);
        if (!cells[n].code || !cells[n].output) {
            free(cells[n].code); free(cells[n].output); break;
        }
        strcpy(cells[n].code,   code_buf);
        strcpy(cells[n].output, out_buf);
        n++;
        p = end;
    }
    free(src);
    *cell_count_out = n;
    return n;
}

/* Capture output from executing SPECTRA source in *interp*.
   Returns heap-allocated captured string (caller frees), or NULL on error. */
static char* nb_exec_capture(Interpreter* interp, const char* src) {
    /* We can't easily redirect C stdout at the interpreter level here,
     * so we use a temporary file as a capture buffer. */
    char tmp_path[512];
#ifdef _WIN32
    char tmp_dir[256] = {0};
    GetTempPathA(sizeof(tmp_dir), tmp_dir);
    snprintf(tmp_path, sizeof(tmp_path), "%snb_cap_%u.txt", tmp_dir, (unsigned)GetCurrentProcessId());
#else
    snprintf(tmp_path, sizeof(tmp_path), "/tmp/nb_cap_%u.txt", (unsigned)getpid());
#endif

    /* Redirect stdout to file */
    fflush(stdout);
    int saved_stdout = -1;
#ifdef _WIN32
    saved_stdout = _dup(1);
    FILE* cap = fopen(tmp_path, "w");
    if (cap) { _dup2(_fileno(cap), 1); fclose(cap); }
#else
    saved_stdout = dup(1);
    FILE* cap = fopen(tmp_path, "w");
    if (cap) { dup2(fileno(cap), 1); fclose(cap); }
#endif

    /* Execute */
    Lexer*  lex  = lexer_new(src);
    char* captured = NULL;
    if (lexer_tokenize(lex)) {
        Parser* par = parser_new(lex->tokens, lex->tok_count);
        ASTNode* prog = parser_parse(par);
        if (prog && !par->had_error) {
            interp->signal      = SIG_NONE;
            interp->error_msg[0]= '\0';
            interp->error_line  = 0;
            int ok = interp_run(interp, prog);
            if (!ok) {
                /* Restore stdout first so error goes to real stdout */
                fflush(stdout);
#ifdef _WIN32
                if (saved_stdout >= 0) { _dup2(saved_stdout, 1); _close(saved_stdout); saved_stdout = -1; }
#else
                if (saved_stdout >= 0) { dup2(saved_stdout, 1); close(saved_stdout); saved_stdout = -1; }
#endif
                fprintf(stdout, "[error] line %d: %s\n",
                        interp->error_line, interp->error_msg);
                interp->signal      = SIG_NONE;
                interp->error_msg[0]= '\0';
            }
        } else if (par->had_error) {
            fflush(stdout);
#ifdef _WIN32
            if (saved_stdout >= 0) { _dup2(saved_stdout, 1); _close(saved_stdout); saved_stdout = -1; }
#else
            if (saved_stdout >= 0) { dup2(saved_stdout, 1); close(saved_stdout); saved_stdout = -1; }
#endif
            if (par->error_count > 0)
                fprintf(stdout, "[parse error] %s\n", par->error_msgs[0]);
            else
                fprintf(stdout, "[parse error] %s\n", par->error_msg);
        }
        node_free(prog);
        parser_free(par);
    } else {
        fflush(stdout);
#ifdef _WIN32
        if (saved_stdout >= 0) { _dup2(saved_stdout, 1); _close(saved_stdout); saved_stdout = -1; }
#else
        if (saved_stdout >= 0) { dup2(saved_stdout, 1); close(saved_stdout); saved_stdout = -1; }
#endif
        fprintf(stdout, "[lex error] %s\n", lex->error_msg);
    }
    lexer_free(lex);

    /* Restore stdout */
    fflush(stdout);
#ifdef _WIN32
    if (saved_stdout >= 0) { _dup2(saved_stdout, 1); _close(saved_stdout); }
#else
    if (saved_stdout >= 0) { dup2(saved_stdout, 1); close(saved_stdout); }
#endif

    /* Read captured output */
    FILE* rf = fopen(tmp_path, "r");
    if (rf) {
        fseek(rf, 0, SEEK_END);
        long fsz = ftell(rf); rewind(rf);
        if (fsz > 0) {
            captured = (char*)malloc((size_t)fsz + 1);
            if (captured) {
                size_t got2 = fread(captured, 1, (size_t)fsz, rf);
                captured[got2] = '\0';
            }
        }
        fclose(rf);
        remove(tmp_path);
    }
    if (!captured) {
        captured = (char*)malloc(1);
        if (captured) captured[0] = '\0';
    }
    return captured;
}

/* Helper: trim trailing newline from string in-place */
static void nb_trim_newline(char* s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len-1] == '\n' || s[len-1] == '\r')) s[--len] = '\0';
}

/* Helper: leading spaces count */
static int nb_leading_spaces(const char* s) {
    int n = 0; while (*s == ' ' || *s == '\t') { n++; s++; } return n;
}

/* Helper: does string end with char c (ignoring trailing spaces) */
static int nb_ends_with(const char* s, char c) {
    size_t len = strlen(s);
    while (len > 0 && (s[len-1] == ' ' || s[len-1] == '\t')) --len;
    return len > 0 && s[len-1] == c;
}

static int run_notebook(const char* path) {
    /* Cells array */
    NbCell* cells = (NbCell*)calloc(NB_MAX_CELLS, sizeof(NbCell));
    if (!cells) { fprintf(stderr, "[notebook] out of memory\n"); return 1; }

    int  cell_count = 0;
    int  dirty      = 0;       /* unsaved changes flag */
    char nb_path[512] = {0};  /* current file path */

    /* Banner */
    printf("SPECTRA Notebook v1.0.0-rc1\n");
    printf("Type .help for commands. Ctrl+C to exit.\n");

    /* If a path was given, try to load it */
    if (path) {
        strncpy(nb_path, path, sizeof(nb_path)-1);
        int loaded = nb_load(cells, &cell_count, nb_path);
        if (loaded > 0) {
            printf("Loaded: %s (%d cell%s)\n\n", nb_path, loaded, loaded==1?"":"s");
            /* Display prior cells with code and output */
            for (int i = 0; i < cell_count; i++) {
                /* Print cell code with continuation lines indented */
                const char* cptr = cells[i].code;
                int first_line = 1;
                while (cptr && *cptr) {
                    const char* nl = strchr(cptr, '\n');
                    size_t linelen = nl ? (size_t)(nl - cptr) : strlen(cptr);
                    if (first_line) {
                        printf("[%d] ", cells[i].id);
                        first_line = 0;
                    } else {
                        printf("    ");
                    }
                    printf("%.*s\n", (int)linelen, cptr);
                    cptr = nl ? nl + 1 : NULL;
                }
                /* Print output with arrow prefix */
                if (cells[i].output && cells[i].output[0]) {
                    const char* optr = cells[i].output;
                    while (*optr) {
                        const char* nl = strchr(optr, '\n');
                        size_t linelen = nl ? (size_t)(nl - optr) : strlen(optr);
                        if (linelen > 0 || nl) {
                            printf("\xe2\x86\x92   %.*s\n", (int)linelen, optr);
                        }
                        optr = nl ? nl + 1 : (optr + linelen);
                        if (!nl) break;
                    }
                }
                printf("\n");
            }
        } else if (loaded == 0) {
            printf("Starting new notebook: '%s'\n\n", nb_path);
        } else {
            /* loaded == -1 means file doesn't exist yet — start fresh */
            printf("New notebook: '%s' (file will be created on .save)\n\n", nb_path);
        }
    } else {
        printf("No file specified — use .save <file.spnb> to save.\n\n");
    }

    Interpreter* interp = interp_new();
    char* buf = (char*)malloc(NB_BUF_MAX);
    char  line[NB_LINE_MAX];
    if (!buf) { interp_free(interp); free(cells); return 1; }

    for (;;) {
        int cell_id = cell_count + 1;
        printf("[%d]> ", cell_id);
        fflush(stdout);

        buf[0] = '\0';
        int buf_len = 0;

        if (!fgets(line, sizeof(line), stdin)) { printf("\n"); break; }
        nb_trim_newline(line);

        /* blank line at top level: skip */
        if (line[0] == '\0') continue;

        /* ---- dot-commands ---- */
        if (line[0] == '.') {
            /* .exit / .quit */
            if (strcmp(line, ".exit") == 0 || strcmp(line, ".quit") == 0) {
                if (dirty && cell_count > 0) {
                    printf("[notebook] unsaved changes. Save before exit? [y/n]: ");
                    fflush(stdout);
                    char yn[8] = {0};
                    if (fgets(yn, sizeof(yn), stdin)) {
                        nb_trim_newline(yn);
                        if (yn[0] == 'y' || yn[0] == 'Y') {
                            if (nb_path[0] == '\0') {
                                printf("[notebook] enter filename to save: ");
                                fflush(stdout);
                                if (fgets(nb_path, sizeof(nb_path), stdin))
                                    nb_trim_newline(nb_path);
                            }
                            if (nb_path[0]) {
                                nb_save(cells, cell_count, nb_path);
                                dirty = 0;
                            }
                        }
                    }
                }
                break;
            }

            /* .help */
            if (strcmp(line, ".help") == 0) {
                printf("SPECTRA Notebook commands:\n");
                printf("  .save [file]       Save cells to .spnb file\n");
                printf("  .load <file>       Load a .spnb file\n");
                printf("  .cells             List all cells and outputs\n");
                printf("  .run N             Re-run cell N\n");
                printf("  .delete N          Delete cell N\n");
                printf("  .export <file.sp>  Export all code to a .sp file\n");
                printf("  .clear             Clear all cells (fresh session)\n");
                printf("  .exit / .quit      Exit notebook (prompts to save if unsaved)\n");
                continue;
            }

            /* .save [file] */
            if (strncmp(line, ".save", 5) == 0) {
                const char* arg = line + 5;
                while (*arg == ' ' || *arg == '\t') arg++;
                if (*arg) strncpy(nb_path, arg, sizeof(nb_path)-1);
                if (nb_path[0] == '\0')
                    printf("[notebook] usage: .save <file.spnb>\n");
                else {
                    nb_save(cells, cell_count, nb_path);
                    dirty = 0;
                }
                continue;
            }

            /* .load <file> */
            if (strncmp(line, ".load", 5) == 0 && (line[5] == ' ' || line[5] == '\t')) {
                const char* arg = line + 6;
                while (*arg == ' ' || *arg == '\t') arg++;
                if (!*arg) { printf("[notebook] usage: .load <file.spnb>\n"); continue; }
                /* Reload: free current state, new interpreter */
                interp_free(interp);
                interp_free_global_caches();
                interp = interp_new();
                strncpy(nb_path, arg, sizeof(nb_path)-1);
                int loaded2 = nb_load(cells, &cell_count, nb_path);
                if (loaded2 < 0) {
                    printf("[notebook] failed to load '%s'\n", nb_path);
                } else {
                    printf("[notebook] loaded %d cell(s); re-executing...\n", loaded2);
                    for (int ri = 0; ri < cell_count; ri++) {
                        char* out = nb_exec_capture(interp, cells[ri].code);
                        free(cells[ri].output);
                        cells[ri].output = out ? out : (char*)calloc(1,1);
                    }
                    printf("[notebook] replay complete\n");
                    dirty = 0;
                }
                continue;
            }

            /* .cells */
            if (strcmp(line, ".cells") == 0) {
                if (cell_count == 0) { printf("[notebook] no cells yet\n"); continue; }
                for (int ci = 0; ci < cell_count; ci++) {
                    printf("[%d] code:\n%s\n", cells[ci].id, cells[ci].code);
                    if (cells[ci].output && cells[ci].output[0])
                        printf("    output: %s\n", cells[ci].output);
                }
                continue;
            }

            /* .run N */
            if (strncmp(line, ".run", 4) == 0 && (line[4] == ' ' || line[4] == '\t')) {
                int n = atoi(line + 5);
                int found = -1;
                for (int ci = 0; ci < cell_count; ci++)
                    if (cells[ci].id == n) { found = ci; break; }
                if (found < 0) {
                    printf("[notebook] cell %d not found\n", n);
                } else {
                    char* out = nb_exec_capture(interp, cells[found].code);
                    free(cells[found].output);
                    cells[found].output = out ? out : (char*)calloc(1,1);
                    if (cells[found].output[0]) {
                        const char* optr = cells[found].output;
                        while (*optr) {
                            const char* nl = strchr(optr, '\n');
                            size_t linelen = nl ? (size_t)(nl - optr) : strlen(optr);
                            if (linelen > 0 || nl)
                                printf("\xe2\x86\x92   %.*s\n", (int)linelen, optr);
                            optr = nl ? nl + 1 : (optr + linelen);
                            if (!nl) break;
                        }
                    }
                    dirty = 1;
                }
                continue;
            }

            /* .delete N */
            if (strncmp(line, ".delete", 7) == 0 && (line[7] == ' ' || line[7] == '\t')) {
                int n = atoi(line + 8);
                int found = -1;
                for (int ci = 0; ci < cell_count; ci++)
                    if (cells[ci].id == n) { found = ci; break; }
                if (found < 0) {
                    printf("[notebook] cell %d not found\n", n);
                } else {
                    free(cells[found].code);
                    free(cells[found].output);
                    /* Shift remaining cells down */
                    for (int ci = found; ci < cell_count - 1; ci++)
                        cells[ci] = cells[ci + 1];
                    cells[cell_count - 1].code   = NULL;
                    cells[cell_count - 1].output  = NULL;
                    cell_count--;
                    dirty = 1;
                    printf("[notebook] deleted cell %d (%d cell(s) remaining)\n", n, cell_count);
                }
                continue;
            }

            /* .clear */
            if (strcmp(line, ".clear") == 0) {
                for (int ci = 0; ci < cell_count; ci++) {
                    free(cells[ci].code);
                    free(cells[ci].output);
                    cells[ci].code   = NULL;
                    cells[ci].output = NULL;
                }
                cell_count = 0;
                /* Also reset the interpreter state */
                interp_free(interp);
                interp_free_global_caches();
                interp = interp_new();
                dirty = 1;
                printf("[notebook] all cells cleared\n");
                continue;
            }

            /* .export <file> */
            if (strncmp(line, ".export", 7) == 0 && (line[7] == ' ' || line[7] == '\t')) {
                const char* arg = line + 8;
                while (*arg == ' ' || *arg == '\t') arg++;
                if (!*arg) { printf("[notebook] usage: .export <file.sp>\n"); continue; }
                FILE* ef = fopen(arg, "w");
                if (!ef) { printf("[notebook] cannot write '%s'\n", arg); continue; }
                for (int ci = 0; ci < cell_count; ci++) {
                    fprintf(ef, "# Cell %d\n%s\n", cells[ci].id, cells[ci].code);
                }
                fclose(ef);
                printf("[notebook] exported %d cell(s) to '%s'\n", cell_count, arg);
                continue;
            }

            printf("[notebook] unknown command '%s'. Type .help\n", line);
            continue;
        }

        /* ---- collect input (support multi-line) ---- */
        buf_len += snprintf(buf + buf_len, NB_BUF_MAX - buf_len, "%s\n", line);
        int multiline = nb_ends_with(line, ':') || nb_ends_with(line, '\\');
        int depth = multiline ? 1 : 0;

        while (multiline && buf_len < NB_BUF_MAX - 2) {
            printf("...  ");
            fflush(stdout);
            if (!fgets(line, sizeof(line), stdin)) { printf("\n"); break; }
            nb_trim_newline(line);

            if (line[0] == '\0') {
                depth--;
                if (depth <= 0) { multiline = 0; break; }
                buf_len += snprintf(buf + buf_len, NB_BUF_MAX - buf_len, "\n");
                continue;
            }
            int ls = nb_leading_spaces(line);
            if (ls == 0 && !nb_ends_with(line, ':') && !nb_ends_with(line, '\\')) {
                multiline = 0;
                buf_len += snprintf(buf + buf_len, NB_BUF_MAX - buf_len, "%s\n", line);
                break;
            }
            if (nb_ends_with(line, ':') || nb_ends_with(line, '\\')) depth++;
            buf_len += snprintf(buf + buf_len, NB_BUF_MAX - buf_len, "%s\n", line);
        }

        if (buf_len == 0) continue;

        /* Execute and capture output */
        char* output = nb_exec_capture(interp, buf);
        if (!output) output = (char*)calloc(1,1);

        /* Print output with arrow prefix */
        if (output[0]) {
            const char* optr = output;
            while (*optr) {
                const char* nl = strchr(optr, '\n');
                size_t linelen = nl ? (size_t)(nl - optr) : strlen(optr);
                if (linelen > 0 || nl) {
                    printf("\xe2\x86\x92   %.*s\n", (int)linelen, optr);
                }
                optr = nl ? nl + 1 : (optr + linelen);
                if (!nl) break;
            }
        }

        /* Store cell */
        if (cell_count < NB_MAX_CELLS) {
            cells[cell_count].id     = cell_id;
            cells[cell_count].code   = (char*)malloc((size_t)buf_len + 1);
            cells[cell_count].output = output;
            if (cells[cell_count].code) {
                memcpy(cells[cell_count].code, buf, (size_t)buf_len);
                cells[cell_count].code[buf_len] = '\0';
            }
            cell_count++;
            dirty = 1;
        } else {
            free(output);
        }
    }

    /* Auto-save if we have a path and there are unsaved changes */
    if (nb_path[0] && cell_count > 0 && dirty) {
        printf("[notebook] auto-saving to '%s'...\n", nb_path);
        nb_save(cells, cell_count, nb_path);
    }

    /* Cleanup */
    free(buf);
    for (int i = 0; i < cell_count; i++) {
        free(cells[i].code);
        free(cells[i].output);
    }
    free(cells);
    interp_free(interp);
    interp_free_global_caches();
    return 0;
}

/* =========================================================
 * B.3 — spm: SPECTRA Package Manager
 * ========================================================= */

#ifdef _WIN32
#  include <direct.h>    /* _mkdir */
#  define SPM_MKDIR(p)  _mkdir(p)
#else
#  include <sys/types.h>
#  define SPM_MKDIR(p)  mkdir((p), 0755)
#endif

/* Fill `out` with the platform packages directory:
 *   Windows: %APPDATA%\spectra\packages
 *   Other:   ~/.spectra/packages
 */
static void get_packages_dir(char* out, size_t sz) {
#ifdef _WIN32
    const char* appdata = getenv("APPDATA");
    snprintf(out, sz, "%s\\spectra\\packages", appdata ? appdata : ".");
#else
    const char* home = getenv("HOME");
    snprintf(out, sz, "%s/.spectra/packages", home ? home : ".");
#endif
}

/* Recursively create a directory path (like mkdir -p).
 * Works character-by-character: for each separator encountered, attempt
 * _mkdir / mkdir on the prefix so far.  Errors for existing dirs are
 * ignored.  Returns 0 on success (final dir exists), -1 on failure. */
static int spm_mkdir_p(const char* path) {
    char tmp[512];
    size_t len = strlen(path);
    if (len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1);

    for (size_t i = 1; i <= len; i++) {
        if (tmp[i] == '\\' || tmp[i] == '/' || tmp[i] == '\0') {
            char saved = tmp[i];
            tmp[i] = '\0';
            SPM_MKDIR(tmp); /* ignore error — may already exist */
            tmp[i] = saved;
        }
    }
    /* Final attempt for the full path */
    SPM_MKDIR(path);

    /* Verify it now exists */
    struct stat st;
    return (stat(path, &st) == 0) ? 0 : -1;
}

/* Path to the running executable (set at startup via argv[0]). */
static char g_exe_path[512];

/* ---- load_registry ----
 * Locate registry/packages.json beside the executable, find `pkg_name`,
 * and extract url + description.  Returns 1 on success, 0 if not found. */
static int load_registry(const char* pkg_name,
                          char* url_out,  size_t url_sz,
                          char* desc_out, size_t desc_sz,
                          char* ver_out,  size_t ver_sz) {
    char reg_path[512];
    strncpy(reg_path, g_exe_path, sizeof(reg_path) - 1);
    reg_path[sizeof(reg_path) - 1] = '\0';

    /* Strip filename, keep trailing separator */
    char* slash = strrchr(reg_path, '\\');
    char* fwd   = strrchr(reg_path, '/');
    if (fwd > slash) slash = fwd;
    if (slash) *(slash + 1) = '\0';
    else { reg_path[0] = '.'; reg_path[1] = '\\'; reg_path[2] = '\0'; }

    strncat(reg_path, "registry/packages.json",
            sizeof(reg_path) - strlen(reg_path) - 1);

    FILE* f = fopen(reg_path, "rb");
    if (!f) return 0;

    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    rewind(f);
    if (fsz <= 0 || fsz > 65536) { fclose(f); return 0; }

    char* buf = (char*)malloc((size_t)fsz + 1);
    if (!buf) { fclose(f); return 0; }
    fread(buf, 1, (size_t)fsz, f);
    fclose(f);
    buf[fsz] = '\0';

    /* Find "pkg_name": { ... } */
    char key[256];
    snprintf(key, sizeof(key), "\"%s\"", pkg_name);
    char* pos = strstr(buf, key);
    if (!pos) { free(buf); return 0; }

    /* Helper: extract the string value after "field": " */
    /* We search forward from pos for each field. */

    /* url */
    char* up = strstr(pos, "\"url\"");
    char* dp = strstr(pos, "\"description\"");
    char* vp = strstr(pos, "\"version\"");
    /* Make sure we don't accidentally grab a field from the NEXT package */
    char* next_pkg = strstr(pos + strlen(key), "\"url\"");
    (void)next_pkg; /* each field search is local to the first match */

    if (!up) { free(buf); return 0; }
    /* Skip: "url": " */
    up = strchr(up + 5, '"');
    if (!up) { free(buf); return 0; }
    up++; /* start of value */
    char* ue = strchr(up, '"');
    if (!ue) { free(buf); return 0; }
    size_t ulen = (size_t)(ue - up);
    if (ulen >= url_sz) ulen = url_sz - 1;
    memcpy(url_out, up, ulen);
    url_out[ulen] = '\0';

    if (dp) {
        dp = strchr(dp + 13, '"');
        if (dp) { dp++;
            char* de = strchr(dp, '"');
            if (de) {
                size_t dlen = (size_t)(de - dp);
                if (dlen >= desc_sz) dlen = desc_sz - 1;
                memcpy(desc_out, dp, dlen);
                desc_out[dlen] = '\0';
            }
        }
    }

    if (vp) {
        vp = strchr(vp + 9, '"');
        if (vp) { vp++;
            char* ve = strchr(vp, '"');
            if (ve) {
                size_t vlen = (size_t)(ve - vp);
                if (vlen >= ver_sz) vlen = ver_sz - 1;
                memcpy(ver_out, vp, vlen);
                ver_out[vlen] = '\0';
            }
        }
    }

    free(buf);
    return 1;
}

/* ---- spm_list_all_registry ----
 * Read registry/packages.json and print all entries (filtered by query). */
static int spm_search_registry(const char* query) {
    char reg_path[512];
    strncpy(reg_path, g_exe_path, sizeof(reg_path) - 1);
    reg_path[sizeof(reg_path) - 1] = '\0';

    char* slash = strrchr(reg_path, '\\');
    char* fwd   = strrchr(reg_path, '/');
    if (fwd > slash) slash = fwd;
    if (slash) *(slash + 1) = '\0';
    else { reg_path[0] = '.'; reg_path[1] = '\\'; reg_path[2] = '\0'; }

    strncat(reg_path, "registry/packages.json",
            sizeof(reg_path) - strlen(reg_path) - 1);

    FILE* f = fopen(reg_path, "rb");
    if (!f) {
        fprintf(stderr, "spm: registry not found at %s\n", reg_path);
        return 1;
    }

    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    rewind(f);
    if (fsz <= 0 || fsz > 65536) { fclose(f); return 1; }

    char* buf = (char*)malloc((size_t)fsz + 1);
    if (!buf) { fclose(f); return 1; }
    fread(buf, 1, (size_t)fsz, f);
    fclose(f);
    buf[fsz] = '\0';

    printf("Available packages:\n");

    /* Walk "packages": { ... } block looking for entries */
    char* p = strstr(buf, "\"packages\"");
    if (!p) { free(buf); return 0; }
    p = strchr(p, '{');
    if (!p) { free(buf); return 0; }

    /* Scan for "name": { blocks */
    p++;
    while (*p) {
        /* Find next quoted key */
        char* qs = strchr(p, '"');
        if (!qs) break;
        char* qe = strchr(qs + 1, '"');
        if (!qe) break;
        size_t nlen = (size_t)(qe - qs - 1);
        if (nlen == 0 || nlen >= 128) { p = qe + 1; continue; }

        char name[128];
        memcpy(name, qs + 1, nlen);
        name[nlen] = '\0';

        /* Skip to the { for this entry */
        char* brace = strchr(qe + 1, '{');
        if (!brace) break;

        /* Extract url, description, version from this block */
        char url[256]  = {0};
        char desc[256] = {0};
        char ver[32]   = {0};

        char* up = strstr(brace, "\"url\"");
        char* dp = strstr(brace, "\"description\"");
        char* vp = strstr(brace, "\"version\"");

        if (up) {
            char* us = strchr(up + 5, '"');
            if (us) { us++;
                char* ue = strchr(us, '"');
                if (ue) { size_t l = (size_t)(ue-us); if(l>=sizeof(url)) l=sizeof(url)-1; memcpy(url,us,l); url[l]='\0'; }
            }
        }
        if (dp) {
            char* ds = strchr(dp + 13, '"');
            if (ds) { ds++;
                char* de = strchr(ds, '"');
                if (de) { size_t l = (size_t)(de-ds); if(l>=sizeof(desc)) l=sizeof(desc)-1; memcpy(desc,ds,l); desc[l]='\0'; }
            }
        }
        if (vp) {
            char* vs = strchr(vp + 9, '"');
            if (vs) { vs++;
                char* ve = strchr(vs, '"');
                if (ve) { size_t l = (size_t)(ve-vs); if(l>=sizeof(ver)) l=sizeof(ver)-1; memcpy(ver,vs,l); ver[l]='\0'; }
            }
        }

        /* Apply query filter */
        int match = 1;
        if (query && query[0]) {
            /* Case-insensitive substring match on name or description */
            char lname[128], ldesc[256], lq[256];
            size_t i;
            for (i = 0; i < strlen(name)+1; i++) lname[i] = (char)tolower((unsigned char)name[i]);
            for (i = 0; i < strlen(desc)+1; i++) ldesc[i] = (char)tolower((unsigned char)desc[i]);
            for (i = 0; i < strlen(query)+1 && i < sizeof(lq)-1; i++) lq[i] = (char)tolower((unsigned char)query[i]);
            lq[sizeof(lq)-1] = '\0';
            match = (strstr(lname, lq) != NULL || strstr(ldesc, lq) != NULL);
        }

        if (match) {
            printf("  %-16s %-44s %s\n", name, desc, ver);
        }

        /* Advance past this entry's closing brace */
        char* close = strchr(brace, '}');
        if (!close) break;
        p = close + 1;
    }

    free(buf);
    return 0;
}

/* ---- spm_info ---- */
static int spm_info(int argc, char** argv) {
    if (argc < 1) {
        fprintf(stderr, "Usage: spectra spm info <package-name>\n");
        return 1;
    }
    const char* name = argv[0];

    char url[256]  = {0};
    char desc[256] = {0};
    char ver[32]   = {0};

    if (!load_registry(name, url, sizeof(url), desc, sizeof(desc), ver, sizeof(ver))) {
        fprintf(stderr, "spm: unknown package '%s'. Use 'spm search' to browse.\n", name);
        return 1;
    }

    /* Check whether it's installed */
    char pkg_dir[512];
    get_packages_dir(pkg_dir, sizeof(pkg_dir));
    char target[768];
#ifdef _WIN32
    snprintf(target, sizeof(target), "%s\\%s", pkg_dir, name);
#else
    snprintf(target, sizeof(target), "%s/%s", pkg_dir, name);
#endif
    struct stat st;
    const char* status = (stat(target, &st) == 0) ? "installed" : "not installed";

    printf("Package:     %s\n", name);
    printf("URL:         %s\n", url);
    printf("Description: %s\n", desc);
    printf("Version:     %s\n", ver);
    printf("Status:      %s\n", status);
    return 0;
}

/* ---- spm search ---- */
static int spm_search(int argc, char** argv) {
    const char* query = (argc >= 1) ? argv[0] : NULL;
    return spm_search_registry(query);
}

/* Check whether `git` is on PATH.
 * Returns 1 if found, 0 if not. */
static int spm_git_available(void) {
#ifdef _WIN32
    return (system("where git >nul 2>&1") == 0);
#else
    return (system("which git >/dev/null 2>&1") == 0);
#endif
}

/* ---- spm install ---- */
static int spm_install(int argc, char** argv) {
    if (argc < 1) {
        fprintf(stderr, "Usage: spectra spm install <github-url | user/repo | package-name>\n");
        return 1;
    }
    const char* arg = argv[0];

    /* Derive clone URL and package name from the argument:
     *   https://github.com/...  → use as-is
     *   user/repo               → https://github.com/user/repo.git
     *   name                    → registry lookup (stubbed: treat as local name only)
     */
    char clone_url[512];
    char pkg_name[128];

    if (strncmp(arg, "https://", 8) == 0 || strncmp(arg, "http://", 7) == 0) {
        /* Full URL — extract last path component as name */
        strncpy(clone_url, arg, sizeof(clone_url) - 1);
        clone_url[sizeof(clone_url) - 1] = '\0';

        /* Find last '/' in URL */
        const char* last_slash = strrchr(arg, '/');
        const char* name_start = last_slash ? last_slash + 1 : arg;
        strncpy(pkg_name, name_start, sizeof(pkg_name) - 1);
        pkg_name[sizeof(pkg_name) - 1] = '\0';

        /* Strip trailing .git if present */
        size_t nl = strlen(pkg_name);
        if (nl > 4 && strcmp(pkg_name + nl - 4, ".git") == 0)
            pkg_name[nl - 4] = '\0';
    } else {
        /* Check for user/repo shorthand */
        const char* slash = strchr(arg, '/');
        if (slash) {
            /* user/repo → https://github.com/user/repo.git */
            snprintf(clone_url, sizeof(clone_url), "https://github.com/%s.git", arg);
            /* Package name = repo part (after last slash) */
            const char* last_slash = strrchr(arg, '/');
            strncpy(pkg_name, last_slash ? last_slash + 1 : arg, sizeof(pkg_name) - 1);
            pkg_name[sizeof(pkg_name) - 1] = '\0';
        } else {
            /* Plain name — look up in registry */
            char reg_url[256]  = {0};
            char reg_desc[256] = {0};
            char reg_ver[32]   = {0};
            if (!load_registry(arg, reg_url, sizeof(reg_url),
                                    reg_desc, sizeof(reg_desc),
                                    reg_ver, sizeof(reg_ver))) {
                fprintf(stderr,
                    "spm: unknown package '%s'. "
                    "Use 'spm search' to browse or provide a full URL.\n", arg);
                return 1;
            }
            strncpy(clone_url, reg_url, sizeof(clone_url) - 1);
            clone_url[sizeof(clone_url) - 1] = '\0';
            strncpy(pkg_name, arg, sizeof(pkg_name) - 1);
            pkg_name[sizeof(pkg_name) - 1] = '\0';
        }
    }

    if (pkg_name[0] == '\0') {
        fprintf(stderr, "spm: could not determine package name from '%s'\n", arg);
        return 1;
    }

    /* Check git is available */
    if (!spm_git_available()) {
        fprintf(stderr, "spm: 'git' not found on PATH — cannot clone packages\n");
        return 1;
    }

    /* Build packages directory and target path */
    char pkg_dir[512];
    get_packages_dir(pkg_dir, sizeof(pkg_dir));

    char target[768];
#ifdef _WIN32
    snprintf(target, sizeof(target), "%s\\%s", pkg_dir, pkg_name);
#else
    snprintf(target, sizeof(target), "%s/%s", pkg_dir, pkg_name);
#endif

    /* Check if already installed */
    struct stat st;
    if (stat(target, &st) == 0) {
        printf("spm: '%s' is already installed — use `spectra spm update %s` to upgrade\n",
               pkg_name, pkg_name);
        return 0;
    }

    /* Ensure packages directory exists */
    if (spm_mkdir_p(pkg_dir) != 0) {
        fprintf(stderr, "spm: failed to create packages directory: %s\n", pkg_dir);
        return 1;
    }

    /* Run git clone */
    char cmd[65536];
#ifdef _WIN32
    snprintf(cmd, sizeof(cmd), "git clone \"%s\" \"%s\"", clone_url, target);
#else
    snprintf(cmd, sizeof(cmd), "git clone '%s' '%s'", clone_url, target);
#endif
    int ret = system(cmd);
    if (ret != 0) {
        fprintf(stderr, "spm: git clone failed (exit %d)\n", ret);
        return 1;
    }

    printf("Installed: %s -> %s\n", pkg_name, target);
    return 0;
}

/* ---- spm remove ---- */
static int spm_remove(int argc, char** argv) {
    if (argc < 1) {
        fprintf(stderr, "Usage: spectra spm remove <package-name>\n");
        return 1;
    }
    const char* name = argv[0];

    char pkg_dir[512];
    get_packages_dir(pkg_dir, sizeof(pkg_dir));

    char target[768];
#ifdef _WIN32
    snprintf(target, sizeof(target), "%s\\%s", pkg_dir, name);
#else
    snprintf(target, sizeof(target), "%s/%s", pkg_dir, name);
#endif

    struct stat st;
    if (stat(target, &st) != 0) {
        fprintf(stderr, "spm: package '%s' is not installed\n", name);
        return 1;
    }

    /* Remove directory tree */
    char cmd[900];
#ifdef _WIN32
    snprintf(cmd, sizeof(cmd), "rmdir /s /q \"%s\"", target);
#else
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", target);
#endif
    int ret = system(cmd);
    if (ret != 0) {
        fprintf(stderr, "spm: failed to remove '%s'\n", target);
        return 1;
    }

    printf("Removed: %s\n", name);
    return 0;
}

/* ---- spm list ---- */
static int spm_list(void) {
    char pkg_dir[512];
    get_packages_dir(pkg_dir, sizeof(pkg_dir));

#ifdef _WIN32
    /* Use FindFirstFile to enumerate directories */
    char pattern[600];
    snprintf(pattern, sizeof(pattern), "%s\\*", pkg_dir);

    WIN32_FIND_DATAA ffd;
    HANDLE hFind = FindFirstFileA(pattern, &ffd);
    if (hFind == INVALID_HANDLE_VALUE) {
        printf("No packages installed.\n");
        return 0;
    }

    int count = 0;
    do {
        if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (strcmp(ffd.cFileName, ".") == 0 || strcmp(ffd.cFileName, "..") == 0)
                continue;
            char full[768];
            snprintf(full, sizeof(full), "%s\\%s", pkg_dir, ffd.cFileName);
            printf("  %-24s  %s\n", ffd.cFileName, full);
            count++;
        }
    } while (FindNextFileA(hFind, &ffd));
    FindClose(hFind);

    if (count == 0)
        printf("No packages installed.\n");
#else
    DIR* d = opendir(pkg_dir);
    if (!d) {
        printf("No packages installed.\n");
        return 0;
    }
    int count = 0;
    struct dirent* entry;
    while ((entry = readdir(d)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        char full[768];
        snprintf(full, sizeof(full), "%s/%s", pkg_dir, entry->d_name);
        struct stat st;
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
            printf("  %-24s  %s\n", entry->d_name, full);
            count++;
        }
    }
    closedir(d);
    if (count == 0)
        printf("No packages installed.\n");
#endif
    return 0;
}

/* ---- spm update ---- */
static int spm_update(int argc, char** argv) {
    if (argc < 1) {
        fprintf(stderr, "Usage: spectra spm update <package-name>\n");
        return 1;
    }
    const char* name = argv[0];

    if (!spm_git_available()) {
        fprintf(stderr, "spm: 'git' not found on PATH\n");
        return 1;
    }

    char pkg_dir[512];
    get_packages_dir(pkg_dir, sizeof(pkg_dir));

    char target[768];
#ifdef _WIN32
    snprintf(target, sizeof(target), "%s\\%s", pkg_dir, name);
#else
    snprintf(target, sizeof(target), "%s/%s", pkg_dir, name);
#endif

    struct stat st;
    if (stat(target, &st) != 0) {
        fprintf(stderr, "spm: package '%s' is not installed\n", name);
        return 1;
    }

    char cmd[900];
#ifdef _WIN32
    snprintf(cmd, sizeof(cmd), "cd /d \"%s\" && git pull", target);
#else
    snprintf(cmd, sizeof(cmd), "cd '%s' && git pull", target);
#endif
    int ret = system(cmd);
    return (ret == 0) ? 0 : 1;
}

/* ---- spm init ---- */
static int spm_init(void) {
    /* Write spectra.pkg in cwd */
    const char* pkg_file = "spectra.pkg";

    /* Check if it already exists */
    struct stat st;
    if (stat(pkg_file, &st) == 0) {
        printf("spm: spectra.pkg already exists in current directory\n");
        return 0;
    }

    FILE* f = fopen(pkg_file, "w");
    if (!f) {
        fprintf(stderr, "spm: cannot create spectra.pkg: %s\n", pkg_file);
        return 1;
    }
    fprintf(f,
        "{\n"
        "  \"name\": \"my-project\",\n"
        "  \"version\": \"0.1.0\",\n"
        "  \"dependencies\": {}\n"
        "}\n");
    fclose(f);
    printf("Created spectra.pkg\n");
    return 0;
}

/* ---- spm dispatcher ---- */
static int run_spm(int argc, char** argv) {
    if (argc < 1) {
        fprintf(stderr,
            "Usage: spectra spm <subcommand> [args]\n"
            "Subcommands:\n"
            "  install <url|user/repo|name>  Clone and install a package\n"
            "  remove  <name>                Remove an installed package\n"
            "  list                          List installed packages\n"
            "  update  <name>                Pull latest changes for a package\n"
            "  init                          Create spectra.pkg in current directory\n"
            "  search  [query]               Browse the package registry\n"
            "  info    <name>                Show details for a registry package\n");
        return 1;
    }
    const char* sub = argv[0];
    if (strcmp(sub, "install") == 0) return spm_install(argc - 1, argv + 1);
    if (strcmp(sub, "remove")  == 0) return spm_remove(argc - 1, argv + 1);
    if (strcmp(sub, "list")    == 0) return spm_list();
    if (strcmp(sub, "update")  == 0) return spm_update(argc - 1, argv + 1);
    if (strcmp(sub, "init")    == 0) return spm_init();
    if (strcmp(sub, "search")  == 0) return spm_search(argc - 1, argv + 1);
    if (strcmp(sub, "info")    == 0) return spm_info(argc - 1, argv + 1);
    fprintf(stderr, "spm: unknown subcommand '%s'\n", sub);
    return 1;
}

/* =========================================================
 * main
 * ========================================================= */

int main(int argc, char** argv) {
    /* Store executable path for registry lookup (B.4) */
    if (argc >= 1) {
        strncpy(g_exe_path, argv[0], sizeof(g_exe_path) - 1);
        g_exe_path[sizeof(g_exe_path) - 1] = '\0';
    }

    /* Rotate audit log at startup (E.7) */
    rotate_audit_log();

    /* No arguments → interactive REPL */
    if (argc == 1) {
        repl_run();
        return 0;
    }

    const char* cmd = argv[1];

    /* ── help ── */
    if (strcmp(cmd, "help")     == 0 ||
        strcmp(cmd, "--help")   == 0 ||
        strcmp(cmd, "-h")       == 0) {
        print_help();
        return 0;
    }

    /* ── version ── */
    if (strcmp(cmd, "version")   == 0 ||
        strcmp(cmd, "--version") == 0 ||
        strcmp(cmd, "-v")        == 0) {
        printf("SPECTRA v1.0.0-rc1\n");
        printf("Build: 2026-05-28\n");
        printf("Interpreter: tree-walk + bytecode VM (59 opcodes)\n");
        printf("Targets:     spectra run | vm | compile | check | fmt | repl | lsp\n");
        return 0;
    }

    /* ── repl ── */
    if (strcmp(cmd, "repl") == 0) {
        repl_run();
        return 0;
    }

    /* ── run [--untrusted | --signed] <file> ── */
    if (strcmp(cmd, "run") == 0) {
        int mode = 0;   /* 0 = trusted; 1 = --untrusted; 2 = --signed */
        const char* path = NULL;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--untrusted") == 0) mode = 1;
            else if (strcmp(argv[i], "--signed") == 0) mode = 2;
            else if (!path) path = argv[i];
        }
        if (!path) {
            fprintf(stderr,
                "Usage: spectra run [--untrusted | --signed] <file.sp>\n");
            return 1;
        }
        return run_file(path, 0, mode);
    }

    /* ── sign --as <peer> <file.sp> ── */
    if (strcmp(cmd, "sign") == 0) {
        const char* peer = NULL;
        const char* path = NULL;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--as") == 0 && i + 1 < argc) {
                peer = argv[++i];
            } else if (!path) path = argv[i];
        }
        if (!peer || !path) {
            fprintf(stderr,
                "Usage: spectra sign --as <peer> <file.sp>\n"
                "Rewrites <file.sp> in place, prepending a "
                "# spectra-sig: header.\n");
            return 1;
        }
        TrustTable tt; trust_load(&tt);
        const TrustPeer* p = trust_find(&tt, peer);
        if (!p) {
            fprintf(stderr, "[SPECTRA sign] no trust entry for '%s'\n", peer);
            return 1;
        }
        /* Load file */
        FILE* f = fopen(path, "rb");
        if (!f) { fprintf(stderr, "[SPECTRA sign] cannot open '%s'\n", path); return 1; }
        fseek(f, 0, SEEK_END); long sz = ftell(f); rewind(f);
        char* src = (char*)malloc((size_t)sz + 1);
        fread(src, 1, (size_t)sz, f); src[sz] = '\0'; fclose(f);

        /* Strip any existing `# spectra-sig:` AND `# spectra-nonce:` lines
         * so re-signing produces clean output. */
        size_t body_off = 0;
        char old_peer[64]; char old_sig[65];
        if (spsig_parse_header(src, old_peer, old_sig, &body_off)) {
            /* body_off advanced past the sig line. */
        }
        /* Also skip any pre-existing nonce line. */
        if (strncmp(src + body_off, "# spectra-nonce:", 16) == 0) {
            const char* nl = strchr(src + body_off, '\n');
            if (nl) body_off = (size_t)(nl - src + 1);
        }

        /* Build a fresh body: nonce-line + original body. */
        char nonce_line[96];
        spsig_emit_nonce_line(nonce_line, sizeof(nonce_line));
        size_t old_body_len = strlen(src + body_off);
        size_t new_body_len = strlen(nonce_line) + old_body_len;
        char* new_body = (char*)malloc(new_body_len + 1);
        memcpy(new_body, nonce_line, strlen(nonce_line));
        memcpy(new_body + strlen(nonce_line), src + body_off, old_body_len);
        new_body[new_body_len] = '\0';

        /* Sign the new body (offset 0 in the new buffer). */
        char sig_hex[65];
        spsig_sign(new_body, 0, p->key, p->key_len, sig_hex);

        /* Write: sig header + nonce line + original body. */
        FILE* w = fopen(path, "wb");
        if (!w) { fprintf(stderr, "[SPECTRA sign] cannot write '%s'\n", path);
                  free(src); free(new_body); return 1; }
        fprintf(w, "# spectra-sig: %s %s\n", peer, sig_hex);
        fwrite(new_body, 1, new_body_len, w);
        fclose(w);
        free(src); free(new_body);
        fprintf(stderr, "[SPECTRA sign] signed '%s' as '%s' (with nonce)\n", path, peer);
        return 0;
    }

    /* ── trust list ── */
    if (strcmp(cmd, "trust") == 0) {
        TrustTable tt; trust_load(&tt);
        if (argc < 3 || strcmp(argv[2], "list") == 0) {
            if (tt.count == 0) {
                printf("[trust] no peers configured\n");
                printf("        looked for: $SPECTRA_TRUST_FILE, "
                       ".spectra_trust.json, $HOME/.spectra/trust.json\n");
            } else {
                printf("[trust] %d peer(s):\n", tt.count);
                for (int i = 0; i < tt.count; i++) {
                    printf("  %s — key %zu bytes, caps:", tt.peers[i].name, tt.peers[i].key_len);
                    for (int c = 0; c < tt.peers[i].caps.count; c++)
                        printf(" %s", tt.peers[i].caps.caps[c]);
                    printf("\n");
                }
            }
            return 0;
        }
        fprintf(stderr, "Usage: spectra trust list\n");
        return 1;
    }

    /* ── test <file> ── */
    if (strcmp(cmd, "test") == 0 || strcmp(cmd, "--test") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: spectra test <file.sp>\n");
            return 1;
        }
        return run_file_test(argv[2], 1);
    }

    /* ── profile <file> — B.11 ── */
    if (strcmp(cmd, "profile") == 0 || strcmp(cmd, "--profile") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: spectra profile <file.sp>\n");
            return 1;
        }
        return run_profile(argv[2]);
    }

    /* ── watch <file> ── */
    if (strcmp(cmd, "watch") == 0 || strcmp(cmd, "--watch") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: spectra watch <file.sp>\n");
            return 1;
        }
        return run_watch(argv[2]);
    }

    /* ── vm [--no-jit] <file> ── */
    if (strcmp(cmd, "vm") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: spectra vm [--no-jit] <file.sp>\n");
            return 1;
        }
        int no_jit = 0;
        const char* vm_file = argv[2];
        if (strcmp(argv[2], "--no-jit") == 0) {
            no_jit = 1;
            if (argc < 4) {
                fprintf(stderr, "Usage: spectra vm [--no-jit] <file.sp>\n");
                return 1;
            }
            vm_file = argv[3];
        }
        return run_vm(vm_file, 0, 0, no_jit);
    }

    /* ── vmtest <file> — run via VM with test_mode enabled ── */
    if (strcmp(cmd, "vmtest") == 0 || strcmp(cmd, "--vmtest") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: spectra vmtest <file.sp>\n");
            return 1;
        }
        return run_vm(argv[2], 0, 1, 0);
    }

    /* ── sim <file> ── */
    if (strcmp(cmd, "sim") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: spectra sim <file.sp>\n");
            return 1;
        }
        sim_show_banner();
        return run_file(argv[2], 1, 0);
    }

    /* ── tokens <file> ── */
    if (strcmp(cmd, "tokens") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: spectra tokens <file.sp>\n");
            return 1;
        }
        FILE* f = fopen(argv[2], "rb");
        if (!f) {
            fprintf(stderr, "[SPECTRA] Cannot open '%s'\n", argv[2]);
            return 1;
        }
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        rewind(f);
        char* src = (char*)malloc((size_t)sz + 1);
        if (!src) {
            fprintf(stderr, "[SPECTRA] Out of memory\n");
            fclose(f);
            return 1;
        }
        fread(src, 1, (size_t)sz, f);
        src[sz] = '\0';
        fclose(f);
        Lexer* lex = lexer_new(src);
        if (!lexer_tokenize(lex)) {
            fprintf(stderr, "[SPECTRA] Lex error: %s\n", lex->error_msg);
            lexer_free(lex);
            free(src);
            return 1;
        }
        lexer_dump(lex);
        lexer_free(lex);
        free(src);
        return 0;
    }

    /* ── ast <file> ── */
    if (strcmp(cmd, "ast") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: spectra ast <file.sp>\n");
            return 1;
        }
        FILE* f = fopen(argv[2], "rb");
        if (!f) {
            fprintf(stderr, "[SPECTRA] Cannot open '%s'\n", argv[2]);
            return 1;
        }
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        rewind(f);
        char* src = (char*)malloc((size_t)sz + 1);
        if (!src) {
            fprintf(stderr, "[SPECTRA] Out of memory\n");
            fclose(f);
            return 1;
        }
        fread(src, 1, (size_t)sz, f);
        src[sz] = '\0';
        fclose(f);
        Lexer* lex = lexer_new(src);
        if (!lexer_tokenize(lex)) {
            fprintf(stderr, "[SPECTRA] Lex error: %s\n", lex->error_msg);
            lexer_free(lex);
            free(src);
            return 1;
        }
        Parser* p = parser_new(lex->tokens, lex->tok_count);
        ASTNode* prog = parser_parse(p);
        if (!prog || p->had_error) {
            fprintf(stderr, "[SPECTRA] Parse error: %s\n", p->error_msg);
            parser_free(p);
            lexer_free(lex);
            free(src);
            return 1;
        }
        parser_dump(prog, 0);
        node_free(prog);
        parser_free(p);
        lexer_free(lex);
        free(src);
        return 0;
    }

    /* ── fmt <file> ── */
    if (strcmp(cmd, "fmt") == 0 || strcmp(cmd, "--fmt") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: spectra fmt <file.sp>\n");
            return 1;
        }
        return run_fmt(argv[2]);
    }

    /* ── typecheck <file> ── */
    if (strcmp(cmd, "typecheck") == 0 || strcmp(cmd, "--typecheck") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: spectra typecheck <file.sp>\n");
            return 1;
        }
        return run_typecheck(argv[2]);
    }

    /* ── compile <file> [--target wasm] [-o <outfile>] ── */
    if (strcmp(cmd, "compile") == 0 || strcmp(cmd, "--compile") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: spectra compile [--target wasm] <file.sp> [-o <outfile>]\n");
            return 1;
        }
        const char* src_path = NULL;
        const char* out_override = NULL;
        int target_wasm = 0;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
                out_override = argv[++i];
            } else if (strcmp(argv[i], "--target") == 0 && i + 1 < argc) {
                if (strcmp(argv[i+1], "wasm") == 0) target_wasm = 1;
                i++; /* skip the target value */
            } else if (!src_path && argv[i][0] != '-') {
                src_path = argv[i];
            }
        }
        if (!src_path) {
            fprintf(stderr, "Usage: spectra compile [--target wasm] <file.sp> [-o <outfile>]\n");
            return 1;
        }
        return run_compile(src_path, out_override, target_wasm);
    }

    /* ── check <file> ── */
    if (strcmp(cmd, "check") == 0 || strcmp(cmd, "--check") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: spectra check <file.sp>\n");
            return 1;
        }
        return run_check(argv[2]);
    }

    /* ── doc <file> ── */
    if (strcmp(cmd, "doc") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: spectra doc <file.sp>\n");
            return 1;
        }
        return run_doc(argv[2]);
    }

    /* ── debug <file> — B.7: DAP debugger ── */
    if (strcmp(cmd, "debug") == 0) {
        return run_debug(argc - 2, argv + 2);
    }

    /* ── lsp ── */
    if (strcmp(cmd, "lsp") == 0) {
        lsp_run();
        return 0;
    }

    /* ── notebook [file.spnb] ── */
    if (strcmp(cmd, "notebook") == 0) {
        return run_notebook(argc >= 3 ? argv[2] : NULL);
    }

    /* ── spm <subcommand> [args] ── */
    if (strcmp(cmd, "spm") == 0) {
        return run_spm(argc - 2, argv + 2);
    }

    /* ── Bare filename (ends in .sp) → treat as 'run' ── */
    {
        int len = (int)strlen(cmd);
        if (len > 3 && strcmp(cmd + len - 3, ".sp") == 0) {
            return run_file(cmd, 0, 0);
        }
    }

    fprintf(stderr, "[SPECTRA] Unknown command '%s'. Run 'spectra help'.\n", cmd);
    return 1;
}
