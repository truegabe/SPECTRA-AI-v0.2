#ifndef SPECTRA_THREAD_POOL_H
#define SPECTRA_THREAD_POOL_H

/*
 * thread_pool.h — F.5: Native parallel @parallel using pthreads (MinGW / Linux).
 *
 * Provides spectra_parallel_map(): run a SPECTRA VAL_FUNC over a list in
 * parallel, collecting results in order.  Used by map() when the function
 * has the @parallel decorator.
 *
 * Thread model:
 *   - Up to SPECTRA_MAX_PAR_THREADS threads are launched (min(N, cpu_count, 8)).
 *   - Each thread owns an independent Interpreter child whose globals env is
 *     a fresh child of the parent's globals (read-only copy-on-write semantics:
 *     the child can read parent globals but writes only affect its local env).
 *   - The function AST nodes and closure env are read-only — safe to share.
 *   - String intern table is protected by a mutex in value.c.
 *   - Results are stored into a pre-allocated array (one slot per index).
 *
 * Returns a new VAL_LIST (ref_count 1) on success, NULL on error.
 */

#include "value.h"
#include "interpreter.h"

/* Detect pthreads availability (mirrors value.c logic). */
#if defined(__MINGW32__) || defined(__linux__)
#include <pthread.h>
#define SPECTRA_HAVE_PTHREADS 1
/* Portable void* thread function signature. */
#define THREAD_FUNC_TYPE   void*
#define THREAD_RETURN_VAL  NULL
#else
#define SPECTRA_HAVE_PTHREADS 0
#define THREAD_FUNC_TYPE   void*
#define THREAD_RETURN_VAL  NULL
#endif

#define SPECTRA_MAX_PAR_THREADS 8

/* Run fn over each element of src_list in parallel.
 * parent_interp is used for globals inheritance and error forwarding.
 * Returns a new VAL_LIST of results in the same order as src_list, or NULL on error. */
Value* spectra_parallel_map(Interpreter* parent_interp,
                            Value*       fn,
                            Value*       src_list);

/* Expose whether pthreads support was compiled in. */
int spectra_parallel_available(void);

#endif /* SPECTRA_THREAD_POOL_H */
