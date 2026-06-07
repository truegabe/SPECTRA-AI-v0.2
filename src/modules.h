#ifndef SPECTRA_MODULES_H
#define SPECTRA_MODULES_H
#include "env.h"

/* Forward declaration to avoid pulling in interpreter.h here. */
struct Interpreter;

/* Load a module by name into env.
 * Checks built-in modules first, then searches for <name>.sp in:
 *   1. current working directory
 *   2. directory of the current running file (if known)
 *   3. ~/.spectra/lib/
 * Returns 1 on success, 0 on failure (sets error_msg).
 *
 * `interp` is the caller's interpreter — used to retain imported .sp ASTs
 * and closure envs so their lifetimes match the caller (prevents dangling
 * VAL_FUNC body pointers).  Pass NULL for legacy/no-retain mode (will leak
 * memory but won't crash).
 */
int modules_load(struct Interpreter* interp, Env* env, const char* module_name,
                 const char* names[], int name_count,
                 char error_msg[256]);

/* Register the built-in "neural" module into env */
void modules_register_neural(Env* env);

/* Register the built-in "math" module into env */
void modules_register_math(Env* env);

/* Register the built-in "random" module into env */
void modules_register_random(Env* env);

/* Register the built-in "cortex" module into env */
void modules_register_cortex(Env* env);

/* Register the built-in "federation" module into env */
void modules_register_federation(Env* env);

/* Register the built-in "collections" module namespace into env */
void modules_register_collections_ns(Env* env);

/* Register the built-in "csv" module namespace into env */
void modules_register_csv_ns(Env* env);

/* Register the built-in "test" module namespace into env */
void modules_register_test_ns(Env* env);

/* Install the test module (also sets up atexit summary) */
void modules_register_test(Env* env);

#endif /* SPECTRA_MODULES_H */
