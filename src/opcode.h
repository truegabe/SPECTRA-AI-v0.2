#ifndef SPECTRA_OPCODE_H
#define SPECTRA_OPCODE_H

#include "value.h"
#include <stdint.h>
#include <stdlib.h>

/* =========================================================================
 * OpCode — every instruction the bytecode VM understands.
 *
 * Encoding:
 *   Each instruction is 1 byte (the opcode) + an optional 2-byte
 *   little-endian uint16_t operand.  Instructions that take no operand
 *   still occupy only 1 byte; the operand bytes belong to the next
 *   instruction.
 *
 *   Helpers:
 *     chunk_write(c, byte, line)          — append a raw byte
 *     chunk_write_op(c, op, operand, ln)  — append op + 2 operand bytes
 * ====================================================================== */

typedef enum {
    /* ---- Stack ---- */
    OP_PUSH_CONST   = 0,  /* operand = constant-pool index             */
    OP_PUSH_NULL    = 1,  /* push VAL_NULL                             */
    OP_PUSH_TRUE    = 2,  /* push VAL_BOOL 1                           */
    OP_PUSH_FALSE   = 3,  /* push VAL_BOOL 0                           */
    OP_POP          = 4,  /* discard top of stack                      */
    OP_DUP          = 5,  /* duplicate top of stack                    */

    /* ---- Variables ---- */
    OP_LOAD         = 6,  /* operand = string-pool index (var name)    */
    OP_STORE        = 7,  /* operand = string-pool index               */
    OP_DEFINE       = 8,  /* operand = string-pool index (new binding) */

    /* ---- Arithmetic ---- */
    OP_ADD          = 9,
    OP_SUB          = 10,
    OP_MUL          = 11,
    OP_DIV          = 12,
    OP_MOD          = 13,
    OP_POW          = 14,
    OP_NEG          = 15,  /* unary minus                               */
    OP_NOT          = 16,  /* logical not                               */

    /* ---- Specton ---- */
    OP_SPECT_RESONATE  = 17,
    OP_SPECT_SPREAD    = 18,
    OP_SPECT_INTERFERE = 19,
    OP_SPECT_COLLAPSE  = 20,  /* unary: collapse top-of-stack Specton      */
    OP_SPECT_TO_WAVE   = 21,  /* unary: convert top-of-stack to WAVE       */

    /* ---- Compare ---- */
    OP_EQ           = 22,
    OP_NEQ          = 23,
    OP_LT           = 24,
    OP_GT           = 25,
    OP_LTE          = 26,
    OP_GTE          = 27,

    /* ---- Jump ---- */
    OP_JUMP         = 28,  /* operand = absolute byte offset in chunk   */
    OP_JUMP_FALSE   = 29,  /* pop; jump if falsy                        */
    OP_JUMP_TRUE    = 30,  /* pop; jump if truthy                       */

    /* ---- Functions ---- */
    OP_CALL         = 31,  /* operand = argc; callee below args on stack */
    OP_RETURN       = 32,  /* pop return value; exit current chunk       */
    OP_MAKE_FUNC    = 33,  /* operand = const idx  (VAL_FUNC constant)   */

    /* ---- Methods ---- */
    OP_CALL_METHOD  = 34,  /* two operands: name-str idx (uint16),
                              argc (uint16); obj below args on stack      */

    /* ---- Collections ---- */
    OP_MAKE_ARRAY   = 35,  /* operand = n; pop n values → push array     */
    OP_INDEX_GET    = 36,  /* pop index, pop obj; push obj[index]        */
    OP_INDEX_SET    = 37,  /* pop value, pop index, pop obj; obj[i]=val  */
    OP_GET_ATTR     = 38,  /* operand = name str idx; pop obj; push attr */
    OP_SET_ATTR     = 39,  /* operand = name str idx; pop val, pop obj   */

    /* ---- Scope ---- */
    OP_SCOPE_PUSH   = 40,  /* push a new child environment               */
    OP_SCOPE_POP    = 41,  /* pop back to the parent environment         */

    /* ---- Control ---- */
    OP_HALT         = 42,  /* stop execution                             */

    /* ---- Extra arithmetic ---- */
    OP_FLOOR_DIV    = 43,  /* integer / float floor division (//)        */

    /* ---- Extra collections ---- */
    OP_MAKE_MAP     = 44,  /* operand = n_pairs; pop 2n → push VAL_MAP   */

    /* ---- Membership test ---- */
    OP_IN           = 45,  /* pop container, pop item; push bool (item in container) */

    /* ---- Try / except ---- */
    OP_TRY_BEGIN    = 46,  /* push try frame; encoding after opcode byte:
                              handler_offset lo, handler_offset hi  (2 bytes LE)
                              exc_var_si lo,     exc_var_si hi      (2 bytes LE)
                              exc_var_si == 0xFFFF means no binding              */
    OP_TRY_END      = 47,  /* pop try frame on successful try-body completion    */

    /* ---- Module import ---- */
    OP_IMPORT_MOD   = 48,  /* load a built-in module into globals; encoding:
                              mod_name_si lo, mod_name_si hi  (2 bytes LE)
                              alias_si lo,    alias_si hi     (2 bytes LE)
                              name_count                      (1 byte)
                              name_si[0..name_count-1]        (2 bytes LE each)
                              name_count==0 means import everything
                              alias_si == mod_name_si means no aliasing          */

    /* ---- User exception ---- */
    OP_RAISE        = 49,  /* pop top-of-stack as error message string; raise    */

    /* ---- Result propagation ---- */
    OP_RESULT_CHECK = 50,  /* peek TOS: if it is an err-result map, pop it and
                              OP_RETURN the err-result from the current frame;
                              otherwise leave TOS unchanged (ok path continues)  */

    /* ---- Agentic / reactive primitives (Tier 3) ---- */
    OP_SIG_CLEAR    = 51,  /* clear RETURN/BREAK/CONTINUE signals (not ERROR) — used at end of spawn body */
    OP_THINK_BEGIN  = 52,  /* clear vm->think_emit; push new child scope */
    OP_THINK_END    = 53,  /* operand: name_si LE (0xFFFF = no binding).
                              pop scope; clear non-error signals; if name_si != 0xFFFF,
                              define <name> = think_emit (or null) in current (outer) scope */
    OP_EMIT         = 54,  /* pop TOS, retain into vm->think_emit (releases previous) */
    OP_TEST_BEGIN   = 55,  /* op + desc_si LE + skip_offset LE.
                              if vm->test_mode == 0, jump to skip_offset;
                              else print "[TEST] <desc> ... " and save pass/fail snapshot */
    OP_TEST_END     = 56,  /* print PASS/FAIL based on whether errors occurred since BEGIN;
                              update vm->tests_passed / vm->tests_failed */
    OP_EXPECT_FAIL  = 57,  /* increment vm->tests_failed (called by expect when assertion fails) */

    /* ---- Python-style list literal ---- */
    OP_MAKE_LIST    = 58,  /* operand = n; pop n Values → push VAL_LIST    */

    /* ---- Slice ---- */
    OP_SLICE        = 59,  /* pop step, stop, start, obj; push slice result */

    /* ---- Observe scope ---- */
    OP_OBSERVE_SCOPE = 60, /* collapse all wave Spectons in current frame locals */

    /* ---- Spread call ---- */
    OP_WRAP_SPREAD   = 61, /* pop TOS list; push VAL_SPREAD_SENTINEL(list)   */
    OP_CALL_SPREAD   = 62, /* like OP_CALL but expands VAL_SPREAD_SENTINEL args */

    /* ---- Async / await ---- */
    OP_AWAIT         = 63, /* pop TOS; if Future map unwrap __value__; else push as-is */

    /* ---- JIT-lite peephole fused opcodes (F.2) ---- */
    /* These replace OP_PUSH_CONST idx; OP_ADD/OP_SUB when the constant is
     * an integer, fusing two instructions into one to eliminate a stack push.
     * Operand: constant-pool index (same as OP_PUSH_CONST).
     * Effect: pops TOS (must be VAL_INT), adds/subtracts constants[idx].as.integer,
     *         pushes result back.  Falls through to normal path if types mismatch. */
    OP_ADD_INT_CONST = 64, /* fused: TOS += constants[operand].as.integer          */
    OP_SUB_INT_CONST = 65, /* fused: TOS -= constants[operand].as.integer          */

    /* Placeholder NOP used by the peephole rewriter to fill vacated bytes  */
    OP_NOP           = 66, /* no-op: does nothing, 1 byte, no operand             */

    OP_COUNT        = 67
} OpCode;

/* =========================================================================
 * Chunk — the unit of compiled bytecode.
 * ====================================================================== */

typedef struct {
    uint8_t* code;       /* flat bytecode array                          */
    int      count;      /* bytes used                                   */
    int      cap;        /* bytes allocated                              */

    int*     lines;      /* lines[i] = source line for byte i            */

    Value**  constants;  /* constant pool — each entry is a retained     */
    int      const_count;/*   Value*                                     */
    int      const_cap;

    char**   strings;    /* interned variable-name pool                  */
    int      str_count;
    int      str_cap;

    /* Capability metadata captured from the source's `requires` decl. */
    int      has_requires;
    char     req_caps[32][32];
    int      req_cap_count;
} Chunk;

/* -------------------------------------------------------------------------
 * Chunk API
 * ---------------------------------------------------------------------- */

/* Initialise an empty chunk (all fields zeroed / NULL). */
void chunk_init(Chunk* c);

/* Release all memory owned by the chunk (does NOT free `c` itself). */
void chunk_free(Chunk* c);

/* Append a single raw byte to the bytecode stream. */
void chunk_write(Chunk* c, uint8_t byte, int line);

/* Append an opcode followed by a 2-byte little-endian operand. */
void chunk_write_op(Chunk* c, uint8_t op, uint16_t operand, int line);

/* Add `v` to the constant pool; returns its index.
 * Takes ownership of the reference (does NOT retain). */
int chunk_add_const(Chunk* c, Value* v);

/* Intern a variable/attribute name string; returns its index.
 * The string is copied into the pool. */
int chunk_intern_str(Chunk* c, const char* s);

/* Patch the operand of a previously emitted OP_JUMP* instruction.
 * `offset` is the byte position of the opcode itself;
 * `target` is the absolute byte offset to jump to. */
void chunk_patch_jump(Chunk* c, int offset, int target);

/* -------------------------------------------------------------------------
 * chunk_init / chunk_free implementations (header-inlined for convenience).
 * We use a small .c file (opcode.c) for the real implementations; these
 * prototypes are all that consumers need.
 * ---------------------------------------------------------------------- */

#endif /* SPECTRA_OPCODE_H */
