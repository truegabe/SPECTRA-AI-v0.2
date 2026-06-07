/*
 * spectra2_runner.c — run_spectra2() implementation.
 *
 * This is the bridge between spectra2_main.c and the existing SPECTRA runtime.
 * It sets up the interpreter with source_dir correctly set, then runs the
 * given .sp file — which is always self_hosted/spectra2.sp.
 *
 * This file is compiled into spectra2.exe alongside the existing runtime objects.
 * It is intentionally minimal: no new logic, just wiring.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lexer.h"
#include "parser.h"
#include "interpreter.h"
#include "builtins.h"
#include "value.h"
#include "env.h"
#include "ast.h"

int run_spectra2(const char* entry_point, const char* source_dir) {
    /* ── Read source ── */
    FILE* f = fopen(entry_point, "rb");
    if (!f) {
        fprintf(stderr, "[spectra2] Error: cannot open entry point '%s'\n", entry_point);
        fprintf(stderr, "[spectra2] Make sure you run spectra2.exe from the project root.\n");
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

    /* ── Lex ── */
    Lexer* lex = lexer_new(src);
    if (!lexer_tokenize(lex)) {
        fprintf(stderr, "[spectra2] Lex error in %s: %s\n", entry_point, lex->error_msg);
        lexer_free(lex); free(src); return 1;
    }

    /* ── Parse ── */
    Parser* par = parser_new(lex->tokens, lex->tok_count);
    ASTNode* prog = parser_parse(par);
    if (!prog) {
        fprintf(stderr, "[spectra2] Parse error in %s: %s\n", entry_point, par->error_msg);
        parser_free(par); lexer_free(lex); free(src); return 1;
    }
    parser_free(par);
    lexer_free(lex);
    free(src);

    /* ── Interpreter ── */
    Interpreter* interp = interp_new();

    /* Set source_dir so imports resolve relative to self_hosted/ */
    strncpy(interp->source_dir, source_dir, sizeof(interp->source_dir) - 1);

    int ok = interp_run(interp, prog);

    interp_free_global_caches();
    interp_free(interp);
    node_free(prog);

    return ok ? 0 : 1;
}
