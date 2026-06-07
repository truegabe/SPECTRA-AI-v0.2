/* codegen.h — SPECTRA → C transpiler */

#ifndef SPECTRA_CODEGEN_H
#define SPECTRA_CODEGEN_H

#include "ast.h"

/* =========================================================================
 * CodeGen context
 * ======================================================================= */

/* Per-function variable-declaration tracker (flat; SPECTRA hoists to fn scope) */
typedef struct {
    char names[512][64];
    char types[512][32];   /* C type for each decl (e.g. "const char*") */
    int  count;
} CgDeclSet;

/* Per-program function-signature table.  Persists across function bodies so
 * callers can resolve `divide(10, 2)` to its declared return type even when
 * the caller is itself inside another function (which has reset the local
 * decl set). */
typedef struct {
    char names[256][64];
    char ret_types[256][32];
    char param_names[256][8][64];
    char param_types[256][8][32];   /* "" = not yet known; "_locked_" = user-annotated */
    int  param_count[256];
    int  count;
} CgFuncTable;

typedef struct {
    /* Output buffer */
    char* buf;
    int   len;
    int   cap;

    /* Formatting state */
    int   indent;

    /* Error state */
    int  had_error;
    char error_msg[256];

    /* Unique-name counter for temporaries */
    int  temp_count;

    /* Variable declarations: current function scope */
    CgDeclSet decls;
    int in_func;       /* 1 when inside a function body */

    /* Persistent function-signature table (populated by a forward pass). */
    CgFuncTable funcs;

    /* Whether a SPECTRA main() was emitted */
    int had_spectra_main;

    /* Capability-based security — set from the source's `requires` decl. */
    int  has_requires;
    char req_caps[32][32];
    int  req_cap_count;

    /* B.15: source map — original .sp filename for #line directives */
    char source_filename[512];

    /* Whole-program node, so struct inheritance can resolve parent defs. */
    ASTNode* program;
} CodeGen;

/* =========================================================================
 * Public API
 * ======================================================================= */

/* Initialise a CodeGen on the stack (call before generate). */
void codegen_init(CodeGen* cg);

/* Walk `program` and fill cg->buf with C source.
 * Returns 1 on success, 0 on error (check cg->error_msg). */
int  codegen_generate(CodeGen* cg, ASTNode* program);

/* Return the generated C source (NUL-terminated).
 * Valid until codegen_free() is called. */
const char* codegen_output(const CodeGen* cg);

/* Free heap resources held by the CodeGen. */
void codegen_free(CodeGen* cg);

#endif /* SPECTRA_CODEGEN_H */
