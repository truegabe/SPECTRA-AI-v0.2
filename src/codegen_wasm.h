#ifndef SPECTRA_CODEGEN_WASM_H
#define SPECTRA_CODEGEN_WASM_H

#include <stdio.h>
#include "ast.h"

/* Maximum number of local variables tracked per function */
#define WASM_MAX_LOCALS  128
/* Maximum number of string literals in a module */
#define WASM_MAX_STRINGS 256
/* Maximum number of top-level functions */
#define WASM_MAX_FUNCS   256

/* =========================================================
 * WasmGen — state for one .wat output session
 * ========================================================= */

typedef struct WasmGen {
    FILE* out;              /* output file */
    int   indent;           /* current indentation level (2-space units) */

    /* Linear memory string pool */
    int         string_offset;                       /* next free byte */
    int         string_offsets[WASM_MAX_STRINGS];    /* byte offset of each string */
    const char* string_values[WASM_MAX_STRINGS];     /* pointer into AST node */
    int         string_count;

    /* Per-function local variable tracking */
    char locals[WASM_MAX_LOCALS][64];         /* variable name */
    char local_types[WASM_MAX_LOCALS][16];    /* "i64" or "f64" or "i32" */
    int  local_count;

    /* Function signature table (for return-type inference) */
    char func_names[WASM_MAX_FUNCS][64];
    char func_ret_types[WASM_MAX_FUNCS][8];   /* "i64" or "f64" */
    int  func_count;

    /* Loop/block label counter (for break/continue) */
    int loop_id;
} WasmGen;

/* =========================================================
 * Public API
 * ========================================================= */

/* Initialise a WasmGen.  Pass NULL for `out` to use stdout. */
void wasm_gen_init(WasmGen* g, FILE* out);

/* Emit a complete .wat module from the given SPECTRA program AST. */
void wasm_emit_module(WasmGen* g, ASTNode* program, const char* src_file);

#endif /* SPECTRA_CODEGEN_WASM_H */
