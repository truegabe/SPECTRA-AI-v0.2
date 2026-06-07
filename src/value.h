#ifndef SPECTRA_VALUE_H
#define SPECTRA_VALUE_H
#include "ast.h"
#include <stdio.h>

/* Forward declarations */
typedef struct Value Value;
typedef struct Env   Env;
typedef struct Interpreter Interpreter;

/* Native C function signature */
typedef Value* (*NativeFn)(Interpreter* interp, Value** args, int argc);

typedef enum {
    VAL_SPECT = 0,
    VAL_INT,
    VAL_FLOAT,
    VAL_STR,
    VAL_BOOL,
    VAL_NULL,
    VAL_ARRAY,           /* SpectArray*   */
    VAL_MATRIX,          /* SpectMatrix*  */
    VAL_FUNC,            /* user-defined  */
    VAL_NATIVE,          /* built-in C fn */
    VAL_STRUCT_INSTANCE,
    VAL_USERDATA,         /* opaque pointer with tag and destructor */
    VAL_TYPE_COUNT
} ValType;

struct Value {
    ValType type;
    int     ref_count;
    union {
        Specton      spect;
        int64_t      integer;
        double       number;
        char*        string;      /* heap-allocated, owned */
        int          boolean;
        SpectArray*  array;       /* owned */
        SpectMatrix* matrix;      /* owned */
        NativeFn     native;
        struct {
            char     name[64];
            char**   param_names;  /* heap-allocated */
            int      param_count;
            ASTNode* body;         /* borrowed — ND_FUNC_DEF node */
            Env*     closure;      /* retained */
            int      is_method;
        } func;
        struct {
            char     type_name[64];
            char**   field_names;   /* heap-allocated */
            Value**  fields;        /* heap-allocated, each retained */
            int      field_count;
            Env*     methods;       /* retained */
        } instance;
        struct {
            void*  ptr;             /* opaque heap pointer */
            char   tag[32];         /* type name, e.g. "NNNetwork" */
            void (*free_fn)(void*); /* destructor, may be NULL */
        } userdata;
    } as;
};

/* ── Constructors (ref_count starts at 1) ── */
Value* val_spect(Specton s);
Value* val_int(int64_t n);
Value* val_float(double f);
Value* val_str(const char* s);         /* copies s */
Value* val_str_own(char* s);           /* takes ownership of s */
Value* val_bool(int b);
Value* val_null(void);
Value* val_array(SpectArray* arr);     /* takes ownership */
Value* val_matrix(SpectMatrix* mat);   /* takes ownership */
Value* val_native(NativeFn fn);
Value* val_userdata(void* ptr, const char* tag, void (*free_fn)(void*));
Value* val_func(const char* name, char** params, int nparams, ASTNode* body, Env* closure, int is_method);

/* ── Reference counting ── */
Value* val_retain(Value* v);    /* increment ref_count, return v */
void   val_release(Value* v);   /* decrement; free if 0 */

/* ── Utilities ── */
void   val_print(Value* v);             /* print without newline */
void   val_println(Value* v);           /* print with newline */
char*  val_to_string(Value* v);         /* heap-allocated string, caller frees */
int    val_truthy(Value* v);            /* 0 = falsy */
int    val_equal(Value* a, Value* b);   /* deep equality */
const char* val_type_name(ValType t);

#endif /* SPECTRA_VALUE_H */
