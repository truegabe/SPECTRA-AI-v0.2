#ifndef SPECTRA_INTERP_H
#define SPECTRA_INTERP_H
#include "value.h"
#include "env.h"
#include "ast.h"
#include "capability.h"
#include <time.h>

typedef enum { SIG_NONE=0, SIG_RETURN, SIG_BREAK, SIG_CONTINUE, SIG_ERROR } Signal;

#define SPECTRA_CALL_STACK_MAX 64

typedef struct {
    char func_name[64];
    int  call_line;
} SpectraCallFrame;

/* Named profiling section (used by @profile decorator and profiler.begin/end). */
typedef struct {
    char      name[64];
    long long total_us;   /* accumulated wall-clock microseconds */
    long long start_us;   /* nonzero = currently open (set by begin, cleared by end) */
    int       call_count;
} ProfSection;

typedef struct Interpreter {
    Env*    globals;
    Env*    current_env;
    Signal  signal;
    Value*  return_val;    /* val_retain'd when set */
    char    error_msg[512];
    int     error_line;
    int     call_depth;
    int     cur_line;      /* line of the statement/expression currently executing;
                            * used as a fallback when a native or helper raises an
                            * error with line 0 so the report points at the call site */
    int     spawn_depth;   /* > 0 when executing inside a spawn block — isolates assignments */
    int     sim_mode;      /* 1 = simulator mode — print wave visualizations */
    SpectraCallFrame call_stack[SPECTRA_CALL_STACK_MAX];
    int     call_stack_top;
    /* think block support */
    Value*  think_emit;    /* last value emitted inside a think block */
    /* generator / yield support */
    Value*  yield_list;    /* VAL_LIST accumulator while inside a generator call; NULL otherwise */
    /* drift variable names (just stored for reference; max 64) */
    char    drift_names[64][64];
    int     drift_count;
    /* when conditions */
    struct ASTNode** when_nodes;
    int     when_count;
    int     when_cap;
    int*    when_fired;    /* fired[i] = 1 if condition was true last check */
    /* test mode */
    int     test_mode;
    int     tests_passed;
    int     tests_failed;
    /* capability-based sandbox */
    CapSet  caps;
    /* on change reactive watchers */
    char    on_change_vars[32][64];
    ASTNode* on_change_bodies[32];
    Value*  on_change_prev_vals[32];
    int     on_change_count;
    /* object simulation registry */
    ASTNode* object_defs[32];
    int     object_count;
    int     n_particles;   /* particle count, default 50 */
    /* @time_cap enforcement — set by call_func, checked in interp_exec */
    clock_t time_cap_deadline;   /* absolute clock() deadline; 0 = no cap */
    int     time_cap_limit_secs; /* seconds value for the error message  */

    /* Retained ASTs for imported .sp modules.
     *
     * When a .sp module is imported, its top-level AST is parsed and executed,
     * producing VAL_FUNC values whose `body` field is a *borrowed* pointer into
     * that AST.  If we free the AST after executing the module, those body
     * pointers become dangling and any later call to the imported function
     * walks freed memory (manifests as "unhandled node kind 0", crashes when
     * comparing nulls, segfaults in typeof / tostr, etc.).
     *
     * To keep imported functions callable for the lifetime of the parent
     * interpreter, we park their top-level ASTNodes here and free them all
     * in interp_free.  We also retain the module's globals Env so its closure
     * pointers stay valid (this is handled automatically because val_func()
     * env_retain's the closure, but listing it makes the lifetime explicit). */
    ASTNode** retained_module_asts;
    int       retained_module_count;
    int       retained_module_cap;
    Env**     retained_module_envs;
    int       retained_module_env_count;
    int       retained_module_env_cap;
    /* B.11 — profiler: per-NodeKind aggregate (existing, CLI mode) */
    int         profile_mode;              /* 1 = profiling enabled */
    long long   profile_total_us[128];     /* accumulated microseconds per NodeKind */
    int         profile_call_count[128];   /* call count per NodeKind */

    /* B.11b — named section / @profile function-level profiling
     *
     * Sections are keyed by name (function name or user-supplied string).
     * Both `@profile` on func definitions and `profiler.begin/end` calls
     * write into this same table so the report is unified.
     *
     * start_us != 0  =>  section is currently open (between begin and end).
     */
#define PROF_SECTION_MAX 256
    ProfSection prof_sections[PROF_SECTION_MAX];
    int         prof_section_count;
    /* Directory of the currently executing source file.
     * Set by main.c before running a file so that file-based imports
     * can resolve relative paths (e.g. import hello_module finds
     * self_hosted/hello_module.sp when running self_hosted/test_import.sp). */
    char        source_dir[512];

    /* Module cache (VAL_MAP: module_name → module VAL_MAP).
     *
     * Shared between a parent interpreter and every sub-interpreter it
     * spawns for .sp imports.  When miner.sp does `import pos` and the
     * outer script already loaded pos, the sub-interpreter finds pos in
     * the shared cache and returns the SAME VAL_MAP object.
     *
     * Without this, `env_copy_to(sub->globals, parent_env)` would overwrite
     * the parent's valid pos module with the sub's version, whose closures
     * point to a sub-sub-interpreter env that gets freed when the sub is
     * torn down — a use-after-free crash on any subsequent pos call.
     *
     * Lifetime: init in interp_new(), shared (val_retain) into sub-interps,
     * val_release in interp_free(). */
    Value*      module_cache;
} Interpreter;

/* Append an AST root to the interpreter's retention list so its nodes stay
 * alive until interp_free().  Used by the .sp module loader.
 * Returns 1 on success, 0 on allocation failure (caller may still node_free). */
int  interp_retain_module_ast(Interpreter* interp, ASTNode* prog);

/* Append a closure env to the retention list (same lifetime). */
int  interp_retain_module_env(Interpreter* interp, Env* env);

/* Move a sub-interpreter's retained module envs/ASTs onto the caller so nested
 * imports survive the sub being freed (fixes two-level .sp import crash). */
void interp_adopt_module_retentions(Interpreter* dst, Interpreter* src);

Interpreter* interp_new(void);
void         interp_free(Interpreter* interp);
/* C.7: Free process-global struct/enum constructor context caches.
 * Call once at process exit after all interpreters are freed. */
void         interp_free_global_caches(void);
/* F.3: Simple cycle breaker — breaks direct closure/env reference cycles.
 * Call before interp_free (or interp_free calls it automatically). */
void         interp_gc_collect(Interpreter* interp);

/* Invoke a VAL_FUNC value from a native — used by natives that take a
 * callback (map, filter, reduce, wave_phase_flip).  `fn` must be a
 * VAL_FUNC (not VAL_NATIVE); callers handle the VAL_NATIVE case
 * inline before invoking this.  Returns a new reference; caller frees. */
Value* call_func(Interpreter* interp, Value* fn, Value** args, int argc, int line);
int          interp_run(Interpreter* interp, ASTNode* program);  /* 1=ok, 0=error */
Value*       interp_eval(Interpreter* interp, ASTNode* expr);
void         interp_exec(Interpreter* interp, ASTNode* stmt);
void         interp_exec_block(Interpreter* interp, NodeList* stmts, Env* block_env);
void         interp_error(Interpreter* interp, int line, const char* fmt, ...);
/* B.11 — print profiler hotspot table after a profiled run */
void         interp_print_profile(Interpreter* interp);

/* B.11b — named-section helpers (used by modules.c profiler natives) */
long long    spectra_now_us(void);   /* high-resolution wall-clock microseconds */

/* Find an existing named section or create a new one.
 * Returns NULL if the section table is full. */
ProfSection* profiler_find_or_create(Interpreter* interp, const char* name);

#endif /* SPECTRA_INTERP_H */
