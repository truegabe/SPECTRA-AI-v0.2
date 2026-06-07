/*
 * thread_pool.c — F.5: Native parallel @parallel using pthreads.
 *
 * Implements spectra_parallel_map(): parallel map over a list using
 * one thread per element (up to SPECTRA_MAX_PAR_THREADS).
 *
 * Thread safety:
 *   - Each thread owns an independent Interpreter with its own env stack.
 *   - The parent's globals env is used as read-only parent scope for each thread.
 *   - The function AST and closure env are shared read-only across threads.
 *   - The string intern table in value.c is guarded by g_intern_mutex.
 *   - Results are written to distinct array slots (no concurrent writes to same index).
 */

#include "thread_pool.h"
#include "interpreter.h"
#include "builtins.h"
#include "env.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#if SPECTRA_HAVE_PTHREADS

/* =========================================================================
 * Worker infrastructure
 * ====================================================================== */

typedef struct {
    Value*       fn;            /* VAL_FUNC to call — read-only shared */
    Value*       item;          /* the input list element — read-only */
    Env*         parent_globals;/* parent interpreter's globals (read-only) */
    Value**      result_slot;   /* where to store the result */
    int          has_error;     /* set to 1 if the thread encountered an error */
    char         error_msg[256];/* error message if has_error */
} WorkerArg;

static THREAD_FUNC_TYPE worker_fn(void* arg) {
    WorkerArg* wa = (WorkerArg*)arg;

    /* Create a fresh child interpreter. */
    Interpreter* child = (Interpreter*)calloc(1, sizeof(Interpreter));
    if (!child) {
        wa->has_error = 1;
        snprintf(wa->error_msg, sizeof(wa->error_msg),
                 "@parallel: worker: out of memory allocating child interpreter");
        return THREAD_RETURN_VAL;
    }

    /* Build a child globals env whose parent is the parent's globals.
     * This lets the function body see all parent-defined names via the env
     * lookup chain, without the child writing back to parent's env. */
    child->globals     = env_new(wa->parent_globals);
    child->current_env = child->globals;
    child->signal      = SIG_NONE;
    child->return_val  = NULL;

    /* Call the function with the item as argument. */
    Value* item = wa->item;
    Value* result = call_func(child, wa->fn, &item, 1, 0);

    if (!result || child->signal == SIG_ERROR) {
        wa->has_error = 1;
        snprintf(wa->error_msg, sizeof(wa->error_msg),
                 "@parallel: worker error: %s",
                 child->signal == SIG_ERROR ? child->error_msg : "unknown error");
        if (result) val_release(result);
        result = NULL;
    }

    /* Store result (may be NULL on error — caller will check has_error). */
    *(wa->result_slot) = result;

    /* Clean up child interpreter. */
    if (child->return_val) val_release(child->return_val);
    /* When-nodes are NULL in child (we didn't populate them). */
    env_release(child->globals);
    free(child);

    return THREAD_RETURN_VAL;
}

/* =========================================================================
 * Public API
 * ====================================================================== */

Value* spectra_parallel_map(Interpreter* parent_interp,
                            Value*       fn,
                            Value*       src_list) {
    if (!src_list || src_list->type != VAL_LIST) return NULL;
    SpectList* src = src_list->as.list;
    int n = src->length;
    if (n == 0) return val_list_new();

    /* Determine thread count: min(n, cpu_count, MAX_PAR_THREADS). */
    int nthreads = n;
    if (nthreads > SPECTRA_MAX_PAR_THREADS) nthreads = SPECTRA_MAX_PAR_THREADS;

    /* Allocate per-element result slots. */
    Value** results = (Value**)calloc((size_t)n, sizeof(Value*));
    if (!results) {
        interp_error(parent_interp, 0, "@parallel map(): out of memory");
        return NULL;
    }

    /* Allocate worker args — one per thread batch item. */
    WorkerArg* wargs = (WorkerArg*)calloc((size_t)n, sizeof(WorkerArg));
    if (!wargs) {
        free(results);
        interp_error(parent_interp, 0, "@parallel map(): out of memory");
        return NULL;
    }

    /* Launch threads in batches of nthreads. */
    pthread_t* threads = (pthread_t*)calloc((size_t)nthreads, sizeof(pthread_t));
    if (!threads) {
        free(wargs); free(results);
        interp_error(parent_interp, 0, "@parallel map(): out of memory");
        return NULL;
    }

    int error_occurred = 0;
    char error_buf[256] = {0};

    /* Process all n items in batches of nthreads. */
    for (int batch_start = 0; batch_start < n && !error_occurred; ) {
        int batch_end = batch_start + nthreads;
        if (batch_end > n) batch_end = n;
        int batch_size = batch_end - batch_start;

        /* Launch batch. */
        for (int ti = 0; ti < batch_size; ti++) {
            int idx = batch_start + ti;
            wargs[idx].fn             = fn;
            wargs[idx].item           = src->items[idx];
            wargs[idx].parent_globals = parent_interp->globals;
            wargs[idx].result_slot    = &results[idx];
            wargs[idx].has_error      = 0;
            wargs[idx].error_msg[0]   = '\0';

            int rc = pthread_create(&threads[ti], NULL, worker_fn, &wargs[idx]);
            if (rc != 0) {
                /* Thread creation failed — run sequentially as fallback. */
                worker_fn(&wargs[idx]);
                threads[ti] = (pthread_t)0;
            }
        }

        /* Join batch. */
        for (int ti = 0; ti < batch_size; ti++) {
            if ((uintptr_t)threads[ti] != 0)
                pthread_join(threads[ti], NULL);
        }

        /* Check for errors in this batch. */
        for (int ti = 0; ti < batch_size; ti++) {
            int idx = batch_start + ti;
            if (wargs[idx].has_error && !error_occurred) {
                error_occurred = 1;
                snprintf(error_buf, sizeof(error_buf), "%s", wargs[idx].error_msg);
            }
        }

        batch_start = batch_end;
    }

    free(threads);

    if (error_occurred) {
        /* Release any results that were produced before the error. */
        for (int i = 0; i < n; i++) {
            if (results[i]) val_release(results[i]);
        }
        free(wargs);
        free(results);
        interp_error(parent_interp, 0, "%s", error_buf);
        return NULL;
    }

    /* Assemble result list in order. */
    Value* out = val_list_new();
    for (int i = 0; i < n; i++) {
        Value* r = results[i] ? results[i] : val_null();
        val_list_append(out, r);
        if (results[i]) val_release(results[i]);
    }

    free(wargs);
    free(results);
    return out;
}

int spectra_parallel_available(void) { return 1; }

#else /* !SPECTRA_HAVE_PTHREADS */

Value* spectra_parallel_map(Interpreter* parent_interp,
                            Value*       fn,
                            Value*       src_list) {
    /* Fallback: sequential execution with a notice. */
    (void)parent_interp; (void)fn; (void)src_list;
    return NULL; /* caller falls back to sequential map */
}

int spectra_parallel_available(void) { return 0; }

#endif /* SPECTRA_HAVE_PTHREADS */
