#ifndef SPECTRA_VM_H
#define SPECTRA_VM_H

#include "opcode.h"
#include "env.h"
#include "capability.h"

/* =========================================================================
 * VM limits
 * ====================================================================== */

#define VM_STACK_MAX  4096
#define VM_CALL_MAX   256

/* =========================================================================
 * VM — the bytecode execution engine
 * ====================================================================== */

typedef struct {
    Chunk*    chunk;                  /* chunk currently being executed    */
    uint8_t*  ip;                     /* instruction pointer               */
    Value*    stack[VM_STACK_MAX];    /* operand stack (each is retained)  */
    int       sp;                     /* stack pointer: next free slot     */
    Env*      globals;                /* global environment                */
    Env*      current_env;            /* innermost active environment      */
    int       sim_mode;               /* 1 = print wave visualisations     */
    int       had_error;
    char      error_msg[512];
    int       error_line;

    /* ---- Agentic / reactive state (Tier 3) ---- */
    int       spawn_depth;            /* > 0 = inside an isolated spawn/think */
    Value*    think_emit;             /* most recent value from `emit expr`   */
    int       test_mode;              /* 1 = execute test blocks              */
    int       tests_passed;
    int       tests_failed;
    int       test_entry_fail;        /* snapshot of tests_failed at last TEST_BEGIN */
    char      test_desc[256];         /* description from last TEST_BEGIN     */

    /* capability-based sandbox — see capability.h */
    CapSet    caps;

    /* ---- JIT-lite hot-loop detection (F.2) ---- */
    int       jit_enabled;            /* 0 = disabled via --no-jit            */

    /* Directory of the source file being executed — propagated to import stubs
     * so that file-based imports resolve relative paths (e.g. self_hosted/). */
    char      source_dir[512];
} VM;

/* -------------------------------------------------------------------------
 * API
 * ---------------------------------------------------------------------- */

/* Allocate and initialise a new VM (registers built-ins). */
VM*  vm_new(void);

/* Tear down and free a VM. */
void vm_free(VM* vm);

/* Execute `chunk`.  Returns 1 on success, 0 on runtime error. */
int  vm_run(VM* vm, Chunk* chunk);

/* Install all SPECTRA built-ins into vm->globals. */
void vm_register_builtins(VM* vm);

/* Enable (1) or disable (0) the JIT-lite peephole optimizer. */
void vm_set_jit(VM* vm, int enabled);

#endif /* SPECTRA_VM_H */
