/* typechecker.h — Level-1 static type checker for SPECTRA
 *
 * "Level 1" means: only check explicitly-annotated code.
 * Unannotated parameters / variables / returns are silently skipped.
 * No cross-function inference, no generics, no union types.
 *
 * Checks performed:
 *   • Function call arg types vs annotated parameter types
 *   • Annotated variable declarations  (x: int = expr)
 *   • Return statements vs declared function return type
 *   • Augmented-assign type consistency
 */

#ifndef SPECTRA_TYPECHECKER_H
#define SPECTRA_TYPECHECKER_H

#include "ast.h"

/* =========================================================================
 * Function-signature table entry
 * ======================================================================= */
typedef struct {
    char name[64];
    char param_names[16][64];
    char param_types[16][64];   /* "" = unannotated */
    int  param_count;
    char return_type[64];       /* "" = unannotated / void-ish */
} TcFunc;

/* =========================================================================
 * TypeChecker context
 * ======================================================================= */
typedef struct {
    TcFunc  funcs[256];
    int     func_count;

    int     error_count;
    int     warn_count;

    /* Set while checking inside a function body */
    char    cur_func_name[64];
    char    cur_ret_type[64];
    int     in_func;
} TypeChecker;

/* =========================================================================
 * Public API
 * ======================================================================= */

/* Zero-initialise a TypeChecker. */
void tc_init(TypeChecker* tc);

/* Walk the entire program AST.
 * Errors / warnings are printed to stderr.
 * Returns 1 if no errors, 0 if errors were found. */
int  tc_check(TypeChecker* tc, ASTNode* program);

#endif /* SPECTRA_TYPECHECKER_H */
