/* builtins.c — built-in functions for the SPECTRA interpreter */
#include "builtins.h"
#include "interpreter.h"
#include "value.h"
#include "bigint.h"
#include "env.h"
#include "capability.h"
#include "utf8.h"
#include "thread_pool.h"   /* F.5: @parallel map support */
#include "../runtime/specton.h"
#include "../runtime/tensor.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>
#include <time.h>

/* =========================================================
 * Helper macros
 * ========================================================= */

#define NATIVE(name) static Value* builtin_##name(Interpreter* interp, Value** args, int argc)

#define CHECK_ARGC(fn, n) \
    do { if (argc < (n)) { \
        interp_error(interp, 0, "%s expects at least %d arg(s), got %d", #fn, (n), argc); \
        return NULL; \
    } } while(0)

/* Collapse a Specton to an int — works for any mode */
#define ARG_SPECT(i)  (args[i]->type == VAL_SPECT ? args[i]->as.spect : spect_fixed(0))

/* Extract an integer dimension from a shape element (VAL_INT, VAL_SPECT, or VAL_FLOAT) */
static int64_t shape_dim(Value* v) {
    if (!v) return 0;
    if (v->type == VAL_INT)   return v->as.integer;
    if (v->type == VAL_FLOAT) return (int64_t)v->as.number;
    if (v->type == VAL_SPECT) return (int64_t)spect_collapse(v->as.spect);
    return 0;
}

#define ARG_INT(i) \
    (args[i]->type == VAL_INT   ? (int)args[i]->as.integer \
   : args[i]->type == VAL_FLOAT ? (int)args[i]->as.number  \
   : args[i]->type == VAL_BOOL  ? (int)args[i]->as.boolean \
   : args[i]->type == VAL_SPECT ? (int)spect_collapse(args[i]->as.spect) \
   : 0)

#define ARG_FLOAT(i) \
    (args[i]->type == VAL_FLOAT ? args[i]->as.number       \
   : args[i]->type == VAL_INT   ? (double)args[i]->as.integer \
   : args[i]->type == VAL_BOOL  ? (double)args[i]->as.boolean \
   : args[i]->type == VAL_SPECT ? (double)spect_collapse(args[i]->as.spect) \
   : 0.0)

/* =========================================================
 * I/O built-ins
 * ========================================================= */

/* Helper: call __str__ on a struct instance if defined; returns heap string or NULL */
static char* struct_str_method(Interpreter* interp, Value* v) {
    if (!v || v->type != VAL_STRUCT_INSTANCE) return NULL;
    Value* mfn = env_get(v->as.instance.methods, "__str__");
    if (!mfn || mfn->type != VAL_FUNC) return NULL;
    /* Call __str__(self) */
    Value* self_arg = v;
    Value* result = call_func(interp, mfn, &self_arg, 1, 0);
    if (!result || interp->signal == SIG_ERROR) return NULL;
    char* s = NULL;
    if (result->type == VAL_STR && result->as.string)
        s = strdup(result->as.string);
    else {
        s = val_to_string(result);
    }
    val_release(result);
    return s;
}

/* print(...) — print values space-separated with newline */
NATIVE(print) {
    for (int i = 0; i < argc; i++) {
        if (i > 0) printf(" ");
        /* If arg is a struct instance with __str__, call it */
        if (args[i] && args[i]->type == VAL_STRUCT_INSTANCE) {
            char* s = struct_str_method(interp, args[i]);
            if (s) { printf("%s", s); free(s); continue; }
            if (interp->signal == SIG_ERROR) return NULL;
        }
        val_print(args[i]);
    }
    printf("\n");
    return val_null();
}

/* println(x) — alias for print */
NATIVE(println) {
    if (argc == 0) {
        printf("\n");
        return val_null();
    }
    val_println(args[0]);
    return val_null();
}

/* input(prompt?) — read a line from stdin, return val_str */
NATIVE(input) {
    if (argc > 0) {
        /* print prompt without newline */
        char* s = val_to_string(args[0]);
        printf("%s", s);
        free(s);
        fflush(stdout);
    }
    char buf[100000];
    if (!fgets(buf, sizeof(buf), stdin)) {
        return val_str("");
    }
    /* strip trailing newline */
    size_t len = strlen(buf);
    if (len > 0 && buf[len - 1] == '\n') buf[len - 1] = '\0';
    if (len > 1 && buf[len - 2] == '\r') buf[len - 2] = '\0';
    return val_str(buf);
}

/* =========================================================
 * Type-inspection / conversion built-ins
 * ========================================================= */

/* type(x) — return the type name as a string */
NATIVE(type) {
    CHECK_ARGC(type, 1);
    return val_str(val_type_name(args[0]->type));
}

/* isinstance(obj, "TypeName") — true if obj is that type, walking the struct
 * inheritance chain for struct instances; for primitives, matches the type
 * name from type() ("int","float","str","bool","list","map","spect",...). */
extern int spectra_struct_is_a(const char* type_name, const char* target);
NATIVE(isinstance_fn) {
    CHECK_ARGC(isinstance, 2);
    if (args[1]->type != VAL_STR) {
        interp_error(interp, 0, "isinstance: second arg must be a type-name string");
        return NULL;
    }
    const char* target = args[1]->as.string;
    if (args[0]->type == VAL_STRUCT_INSTANCE) {
        return val_bool(spectra_struct_is_a(args[0]->as.instance.type_name, target));
    }
    /* primitive / builtin type check */
    return val_bool(strcmp(val_type_name(args[0]->type), target) == 0);
}

/* int(x) — convert to VAL_INT */
NATIVE(int_cast) {
    CHECK_ARGC(int, 1);
    Value* v = args[0];
    switch (v->type) {
        case VAL_INT:   return val_int(v->as.integer);
        case VAL_BIGINT: return val_bigint(bigint_copy(v->as.bignum));
        case VAL_FLOAT: return val_int((int64_t)v->as.number);
        case VAL_BOOL:  return val_int((int64_t)v->as.boolean);
        case VAL_STR: {
            /* parse exactly; promote to bignum if the digits overflow int64 */
            BigInt* b = bigint_from_string(v->as.string);
            if (b) return val_bigint(b);
            return val_int((int64_t)atoll(v->as.string));
        }
        case VAL_SPECT: return val_int((int64_t)spect_collapse(v->as.spect));
        case VAL_NULL:  return val_int(0);
        default:
            interp_error(interp, 0, "int(): cannot convert type '%s'",
                         val_type_name(v->type));
            return NULL;
    }
}

/* float(x) — convert to VAL_FLOAT */
NATIVE(float_cast) {
    CHECK_ARGC(float, 1);
    Value* v = args[0];
    switch (v->type) {
        case VAL_FLOAT: return val_float(v->as.number);
        case VAL_INT:   return val_float((double)v->as.integer);
        case VAL_BIGINT: return val_float(bigint_to_double(v->as.bignum));
        case VAL_BOOL:  return val_float((double)v->as.boolean);
        case VAL_STR:   return val_float(atof(v->as.string));
        case VAL_SPECT: return val_float((double)spect_collapse(v->as.spect));
        case VAL_NULL:  return val_float(0.0);
        default:
            interp_error(interp, 0, "float(): cannot convert type '%s'",
                         val_type_name(v->type));
            return NULL;
    }
}

/* str(x) — convert to VAL_STR */
NATIVE(str_cast) {
    CHECK_ARGC(str, 1);
    char* s = val_to_string(args[0]);
    return val_str_own(s);
}

/* bool(x) — convert to VAL_BOOL */
NATIVE(bool_cast) {
    CHECK_ARGC(bool, 1);
    return val_bool(val_truthy(args[0]));
}

/* =========================================================
 * Container utilities
 * ========================================================= */

/* len(x) — length of string, array, list, map, or matrix */
NATIVE(len) {
    CHECK_ARGC(len, 1);
    if (args[0]->type == VAL_STR)
        return val_int((int64_t)strlen(args[0]->as.string ? args[0]->as.string : ""));
    if (args[0]->type == VAL_ARRAY)
        return val_int((int64_t)args[0]->as.array->length);
    if (args[0]->type == VAL_LIST)
        return val_int((int64_t)args[0]->as.list->length);
    if (args[0]->type == VAL_MAP)
        return val_int((int64_t)val_map_len(args[0]));
    if (args[0]->type == VAL_MATRIX)
        return val_int((int64_t)(args[0]->as.matrix->rows * args[0]->as.matrix->cols));
    interp_error(interp, 0, "len(): unsupported type %s", val_type_name(args[0]->type));
    return NULL;
}

/* =========================================================
 * range built-in
 * range(stop)
 * range(start, stop)
 * range(start, stop, step)
 *
 * Returns a VAL_STR with the special prefix "__range__start__stop__step"
 * which the for-loop handler in interpreter.c detects and iterates over.
 * ========================================================= */

NATIVE(range) {
    int start = 0, stop = 0, step = 1;
    if (argc == 0) {
        interp_error(interp, 0, "range() requires at least 1 argument");
        return NULL;
    }
    if (argc == 1) {
        stop = ARG_INT(0);
    } else if (argc >= 2) {
        start = ARG_INT(0);
        stop  = ARG_INT(1);
    }
    if (argc >= 3) {
        step = ARG_INT(2);
    }
    if (step == 0) step = 1;

    char buf[256];
    snprintf(buf, sizeof(buf), "__range__%d__%d__%d", start, stop, step);
    return val_str(buf);
}

/* =========================================================
 * Array / matrix factory built-ins
 * ========================================================= */

/* zeros(n) or zeros([r, c])  — accepts VAL_INT, VAL_ARRAY, or VAL_LIST */
NATIVE(zeros) {
    if (argc < 1) {
        interp_error(interp, 0, "zeros() requires 1 argument");
        return NULL;
    }
    Value* v = args[0];
    if (v->type == VAL_INT) {
        size_t n = (size_t)(v->as.integer < 0 ? 0 : v->as.integer);
        return val_array(sarray_zeros(n));
    }
    if (v->type == VAL_ARRAY) {
        SpectArray* shape = v->as.array;
        if (shape->length == 1) {
            int n = (int)spect_collapse(sarray_get(shape, 0));
            if (n < 0) n = 0;
            return val_array(sarray_zeros((size_t)n));
        }
        if (shape->length >= 2) {
            int r = (int)spect_collapse(sarray_get(shape, 0));
            int c = (int)spect_collapse(sarray_get(shape, 1));
            if (r < 0) r = 0;
            if (c < 0) c = 0;
            return val_matrix(smat_zeros((size_t)r, (size_t)c));
        }
    }
    if (v->type == VAL_LIST) {
        SpectList* lst = v->as.list;
        if (lst->length == 1) {
            int n = (int)shape_dim(lst->items[0]);
            if (n < 0) n = 0;
            return val_array(sarray_zeros((size_t)n));
        }
        if (lst->length >= 2) {
            int r = (int)shape_dim(lst->items[0]);
            int c = (int)shape_dim(lst->items[1]);
            if (r < 0) r = 0;
            if (c < 0) c = 0;
            return val_matrix(smat_zeros((size_t)r, (size_t)c));
        }
    }
    interp_error(interp, 0, "zeros(): argument must be int, array, or list");
    return NULL;
}

/* ones(n) or ones([r, c])  — accepts VAL_INT, VAL_ARRAY, or VAL_LIST */
NATIVE(ones) {
    if (argc < 1) {
        interp_error(interp, 0, "ones() requires 1 argument");
        return NULL;
    }
    Value* v = args[0];
    if (v->type == VAL_INT) {
        size_t n = (size_t)(v->as.integer < 0 ? 0 : v->as.integer);
        return val_array(sarray_ones(n));
    }
    if (v->type == VAL_ARRAY) {
        SpectArray* shape = v->as.array;
        if (shape->length == 1) {
            int n = (int)spect_collapse(sarray_get(shape, 0));
            if (n < 0) n = 0;
            return val_array(sarray_ones((size_t)n));
        }
        if (shape->length >= 2) {
            int r = (int)spect_collapse(sarray_get(shape, 0));
            int c = (int)spect_collapse(sarray_get(shape, 1));
            if (r < 0) r = 0;
            if (c < 0) c = 0;
            return val_matrix(smat_ones((size_t)r, (size_t)c));
        }
    }
    if (v->type == VAL_LIST) {
        SpectList* lst = v->as.list;
        if (lst->length == 1) {
            int n = (int)shape_dim(lst->items[0]);
            if (n < 0) n = 0;
            return val_array(sarray_ones((size_t)n));
        }
        if (lst->length >= 2) {
            int r = (int)shape_dim(lst->items[0]);
            int c = (int)shape_dim(lst->items[1]);
            if (r < 0) r = 0;
            if (c < 0) c = 0;
            return val_matrix(smat_ones((size_t)r, (size_t)c));
        }
    }
    interp_error(interp, 0, "ones(): argument must be int, array, or list");
    return NULL;
}

/* raw_alloc(n) — @unsafe raw Specton buffer.
 *
 * Backed by SpectArray under the hood: the user gets a value that supports
 * buf[i] = ... and buf[i] reads, and memory is reclaimed by SPECTRA's
 * ref-count GC.  raw_free() below is a no-op companion so existing @unsafe
 * code compiles and runs identically.                                       */
NATIVE(raw_alloc) {
    (void)interp;
    if (argc < 1 || args[0]->type != VAL_INT) {
        interp_error(interp, 0, "raw_alloc(n): expected an int size");
        return NULL;
    }
    int64_t n = args[0]->as.integer;
    if (n < 0) n = 0;
    SpectArray* a = sarray_alloc((size_t)n);
    if (!a) { interp_error(interp, 0, "raw_alloc: out of memory"); return NULL; }
    return val_array(a);
}

NATIVE(raw_free) {
    (void)interp; (void)args; (void)argc;
    /* No-op: the backing SpectArray is owned by the Value*; when the
     * variable goes out of scope (or is reassigned) the GC reclaims it.
     * Kept for source-compatibility with @unsafe code that explicitly frees. */
    return val_null();
}

/* random_wave(n) or random_wave([r, c])  — accepts VAL_INT, VAL_ARRAY, or VAL_LIST */
NATIVE(random_wave) {
    if (argc < 1) {
        interp_error(interp, 0, "random_wave() requires 1 argument");
        return NULL;
    }
    Value* v = args[0];
    if (v->type == VAL_INT) {
        size_t n = (size_t)(v->as.integer < 0 ? 0 : v->as.integer);
        return val_array(sarray_random_wave(n));
    }
    if (v->type == VAL_ARRAY) {
        SpectArray* shape = v->as.array;
        if (shape->length == 1) {
            int n = (int)spect_collapse(sarray_get(shape, 0));
            if (n < 0) n = 0;
            return val_array(sarray_random_wave((size_t)n));
        }
        if (shape->length >= 2) {
            int r = (int)spect_collapse(sarray_get(shape, 0));
            int c = (int)spect_collapse(sarray_get(shape, 1));
            if (r < 0) r = 0;
            if (c < 0) c = 0;
            return val_matrix(smat_random_wave((size_t)r, (size_t)c));
        }
    }
    if (v->type == VAL_LIST) {
        SpectList* lst = v->as.list;
        if (lst->length == 1) {
            int n = (int)shape_dim(lst->items[0]);
            if (n < 0) n = 0;
            return val_array(sarray_random_wave((size_t)n));
        }
        if (lst->length >= 2) {
            int r = (int)shape_dim(lst->items[0]);
            int c = (int)shape_dim(lst->items[1]);
            if (r < 0) r = 0;
            if (c < 0) c = 0;
            return val_matrix(smat_random_wave((size_t)r, (size_t)c));
        }
    }
    interp_error(interp, 0, "random_wave(): argument must be int, array, or list");
    return NULL;
}

/* fill(shape, val) — fill with a Specton value */
NATIVE(fill) {
    if (argc < 2) {
        interp_error(interp, 0, "fill() requires 2 arguments: fill(shape, val)");
        return NULL;
    }
    Value* shape_val = args[0];
    Value* fill_val  = args[1];

    /* Determine the Specton to fill with */
    Specton sp;
    if (fill_val->type == VAL_SPECT) {
        sp = fill_val->as.spect;
    } else if (fill_val->type == VAL_INT) {
        sp = spect_fixed((uint8_t)(fill_val->as.integer % 10));
    } else if (fill_val->type == VAL_FLOAT) {
        sp = spect_fixed((uint8_t)((int)fill_val->as.number % 10));
    } else {
        sp = spect_fixed(0);
    }

    if (shape_val->type == VAL_INT) {
        size_t n = (size_t)(shape_val->as.integer < 0 ? 0 : shape_val->as.integer);
        return val_array(sarray_fill(n, sp));
    }
    if (shape_val->type == VAL_ARRAY) {
        SpectArray* shape = shape_val->as.array;
        if (shape->length == 1) {
            int n = (int)spect_collapse(sarray_get(shape, 0));
            if (n < 0) n = 0;
            return val_array(sarray_fill((size_t)n, sp));
        }
        if (shape->length >= 2) {
            int r = (int)spect_collapse(sarray_get(shape, 0));
            int c = (int)spect_collapse(sarray_get(shape, 1));
            if (r < 0) r = 0;
            if (c < 0) c = 0;
            return val_matrix(smat_fill((size_t)r, (size_t)c, sp));
        }
    }
    interp_error(interp, 0, "fill(): first argument must be int or array");
    return NULL;
}

/* sizeof(x) — return size of the underlying Specton struct, or type size */
NATIVE(sizeof_fn) {
    /* Without a type-system reflection, we return sizeof(Specton) as a useful constant */
    if (argc == 0) {
        return val_int((int64_t)sizeof(Specton));
    }
    Value* v = args[0];
    switch (v->type) {
        case VAL_INT:   return val_int(sizeof(int64_t));
        case VAL_FLOAT: return val_int(sizeof(double));
        case VAL_SPECT: return val_int(sizeof(Specton));
        case VAL_BOOL:  return val_int(sizeof(int));
        case VAL_ARRAY:
            return val_int((int64_t)(v->as.array->length * sizeof(Specton)));
        case VAL_MATRIX:
            return val_int((int64_t)(v->as.matrix->rows *
                                     v->as.matrix->cols * sizeof(Specton)));
        default:
            return val_int(0);
    }
}

/* =========================================================
 * Math built-ins
 * ========================================================= */

NATIVE(sqrt) {
    CHECK_ARGC(sqrt, 1);
    return val_float(sqrt(ARG_FLOAT(0)));
}

NATIVE(sin_fn) {
    CHECK_ARGC(sin, 1);
    return val_float(sin(ARG_FLOAT(0)));
}
NATIVE(cos_fn) {
    CHECK_ARGC(cos, 1);
    return val_float(cos(ARG_FLOAT(0)));
}
NATIVE(tan_fn) {
    CHECK_ARGC(tan, 1);
    return val_float(tan(ARG_FLOAT(0)));
}
NATIVE(atan2_fn) {
    CHECK_ARGC(atan2, 2);
    return val_float(atan2(ARG_FLOAT(0), ARG_FLOAT(1)));
}
NATIVE(log_fn) {
    CHECK_ARGC(log, 1);
    return val_float(log(ARG_FLOAT(0)));
}
NATIVE(log2_fn) {
    CHECK_ARGC(log2, 1);
    return val_float(log2(ARG_FLOAT(0)));
}
NATIVE(exp_fn) {
    CHECK_ARGC(exp, 1);
    return val_float(exp(ARG_FLOAT(0)));
}
NATIVE(round_fn) {
    CHECK_ARGC(round, 1);
    return val_float(round(ARG_FLOAT(0)));
}
NATIVE(sign_fn) {
    CHECK_ARGC(sign, 1);
    double v = ARG_FLOAT(0);
    return val_float(v > 0.0 ? 1.0 : v < 0.0 ? -1.0 : 0.0);
}

NATIVE(abs_fn) {
    CHECK_ARGC(abs, 1);
    Value* v = args[0];
    if (v->type == VAL_INT) {
        int64_t n = v->as.integer;
        if (n == INT64_MIN) {   /* -INT64_MIN overflows; promote */
            BigInt* b = bigint_from_i64(n);
            BigInt* a = bigint_abs(b);
            bigint_free(b);
            return val_bigint(a);
        }
        return val_int(n < 0 ? -n : n);
    }
    if (v->type == VAL_BIGINT) return val_bigint(bigint_abs(v->as.bignum));
    return val_float(fabs(ARG_FLOAT(0)));
}

/* Reduce a list/array to its min or max value. cmp_lt = 1 → min, 0 → max */
static Value* reduce_minmax_list(Value* v, int cmp_lt) {
    if (v->type == VAL_LIST) {
        SpectList* lst = v->as.list;
        if (lst->length == 0) return val_null();
        Value* best = lst->items[0];
        int all_int = (best->type == VAL_INT);
        double best_f = (best->type == VAL_INT) ? (double)best->as.integer
                      : (best->type == VAL_FLOAT) ? best->as.number
                      : (best->type == VAL_SPECT) ? (double)spect_collapse(best->as.spect)
                      : 0.0;
        for (int i = 1; i < lst->length; i++) {
            Value* it = lst->items[i];
            if (it->type != VAL_INT) all_int = 0;
            double cur = (it->type == VAL_INT)   ? (double)it->as.integer
                       : (it->type == VAL_FLOAT) ? it->as.number
                       : (it->type == VAL_SPECT) ? (double)spect_collapse(it->as.spect)
                       : 0.0;
            int take = cmp_lt ? (cur < best_f) : (cur > best_f);
            if (take) { best = it; best_f = cur; }
        }
        return all_int ? val_int((int64_t)best_f) : val_float(best_f);
    }
    if (v->type == VAL_ARRAY) {
        SpectArray* a = v->as.array;
        if (a->length == 0) return val_null();
        double best_f = (double)spect_collapse(sarray_get(a, 0));
        for (size_t i = 1; i < a->length; i++) {
            double cur = (double)spect_collapse(sarray_get(a, i));
            if (cmp_lt ? (cur < best_f) : (cur > best_f)) best_f = cur;
        }
        return val_int((int64_t)best_f);
    }
    return NULL; /* not reducible */
}

NATIVE(min_fn) {
    (void)interp;
    /* Single list/array arg: reduce */
    if (argc == 1) {
        Value* r = reduce_minmax_list(args[0], 1);
        if (r) return r;
        interp_error(interp, 0, "min(): single argument must be a list or array");
        return NULL;
    }
    CHECK_ARGC(min, 2);
    if (args[0]->type == VAL_INT && args[1]->type == VAL_INT) {
        int64_t a = args[0]->as.integer;
        int64_t b = args[1]->as.integer;
        return val_int(a < b ? a : b);
    }
    double a = ARG_FLOAT(0);
    double b = ARG_FLOAT(1);
    return val_float(a < b ? a : b);
}

NATIVE(max_fn) {
    (void)interp;
    if (argc == 1) {
        Value* r = reduce_minmax_list(args[0], 0);
        if (r) return r;
        interp_error(interp, 0, "max(): single argument must be a list or array");
        return NULL;
    }
    CHECK_ARGC(max, 2);
    if (args[0]->type == VAL_INT && args[1]->type == VAL_INT) {
        int64_t a = args[0]->as.integer;
        int64_t b = args[1]->as.integer;
        return val_int(a > b ? a : b);
    }
    double a = ARG_FLOAT(0);
    double b = ARG_FLOAT(1);
    return val_float(a > b ? a : b);
}

NATIVE(floor_fn) {
    CHECK_ARGC(floor, 1);
    return val_float(floor(ARG_FLOAT(0)));
}

NATIVE(ceil_fn) {
    CHECK_ARGC(ceil, 1);
    return val_float(ceil(ARG_FLOAT(0)));
}

NATIVE(pow_fn) {
    CHECK_ARGC(pow, 2);
    return val_float(pow(ARG_FLOAT(0), ARG_FLOAT(1)));
}

/* =========================================================
 * Specton / Wave built-ins
 * ========================================================= */

/* entropy_sum(arr) — sum of entropy across all Spectons in an array */
NATIVE(entropy_sum) {
    if (argc < 1 || args[0]->type != VAL_ARRAY) {
        return val_float(0.0);
    }
    double sum = 0.0;
    SpectArray* arr = args[0]->as.array;
    for (size_t i = 0; i < arr->length; i++) {
        sum += (double)spect_entropy(sarray_get(arr, i));
    }
    return val_float(sum);
}

/* collapse_all(arr) — collapse all Spectons in an array to fixed values */
NATIVE(collapse_all) {
    if (argc < 1 || args[0]->type != VAL_ARRAY) {
        interp_error(interp, 0, "collapse_all(): expected array argument");
        return NULL;
    }
    SpectArray* result = sarray_collapse_all(args[0]->as.array);
    return val_array(result);
}

/* mean_entropy(arr) — mean entropy across all Spectons */
NATIVE(mean_entropy) {
    if (argc < 1 || args[0]->type != VAL_ARRAY) {
        return val_float(0.0);
    }
    return val_float((double)sarray_mean_entropy(args[0]->as.array));
}

/* seed(n) — seed the Specton RNG */
NATIVE(seed) {
    CHECK_ARGC(seed, 1);
    unsigned int s = (unsigned int)ARG_INT(0);
    spect_seed_rng(s);
    return val_null();
}

/* =========================================================
 * Miscellaneous built-ins
 * ========================================================= */

/* exit(code?) — terminate the process */
NATIVE(exit_fn) {
    int code = 0;
    if (argc > 0) code = ARG_INT(0);
    exit(code);
    return val_null(); /* unreachable */
}

/* assert(cond, msg?) — abort if cond is falsy */
NATIVE(assert_fn) {
    CHECK_ARGC(assert, 1);
    if (!val_truthy(args[0])) {
        if (argc > 1) {
            char* msg = val_to_string(args[1]);
            fprintf(stderr, "[SPECTRA] AssertionError: %s\n", msg);
            free(msg);
        } else {
            fprintf(stderr, "[SPECTRA] AssertionError\n");
        }
        exit(1);
    }
    return val_null();
}

/* =========================================================
 * Higher-order and collection built-ins
 * ========================================================= */

/* list(...) — create a VAL_LIST from arguments */
NATIVE(list_new) {
    Value* lst = val_list_new();
    for (int i = 0; i < argc; i++)
        val_list_append(lst, args[i]);
    return lst;
}

/* dict() — create an empty VAL_MAP */
NATIVE(dict_new) {
    (void)interp; (void)args; (void)argc;
    return val_map_new();
}

/* tostr(x) — convert to string (alias for str cast since "str" is a keyword) */
NATIVE(tostr) {
    if (argc < 1) return val_str("");
    /* If arg is a struct instance with __str__, call it */
    if (args[0] && args[0]->type == VAL_STRUCT_INSTANCE) {
        char* s = struct_str_method(interp, args[0]);
        if (s) { Value* r = val_str(s); free(s); return r; }
        if (interp->signal == SIG_ERROR) return NULL;
    }
    char* s = val_to_string(args[0]);
    Value* r = val_str(s);
    free(s);
    return r;
}

/* toint(x) — convert to int; throws on non-numeric strings */
NATIVE(toint) {
    if (argc < 1) return val_int(0);
    Value* v = args[0];
    if (v->type == VAL_INT)   return val_int(v->as.integer);
    if (v->type == VAL_FLOAT) return val_int((int64_t)v->as.number);
    if (v->type == VAL_BOOL)  return val_int((int64_t)v->as.boolean);
    if (v->type == VAL_SPECT) return val_int((int64_t)spect_collapse(v->as.spect));
    if (v->type == VAL_STR) {
        const char* s = v->as.string ? v->as.string : "";
        /* skip leading whitespace */
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '\0') {
            interp_error(interp, 0, "toint(): cannot convert empty string to int");
            return NULL;
        }
        char* end;
        int64_t result = (int64_t)strtoll(s, &end, 10);
        /* skip trailing whitespace */
        while (*end == ' ' || *end == '\t') end++;
        if (*end != '\0') {
            interp_error(interp, 0, "toint(): invalid literal for int: '%s'", v->as.string);
            return NULL;
        }
        return val_int(result);
    }
    interp_error(interp, 0, "toint(): cannot convert '%s' to int", val_type_name(v->type));
    return NULL;
}

/* tofloat(x) — convert to float; throws on non-numeric strings */
NATIVE(tofloat) {
    if (argc < 1) return val_float(0.0);
    Value* v = args[0];
    if (v->type == VAL_FLOAT) return val_float(v->as.number);
    if (v->type == VAL_INT)   return val_float((double)v->as.integer);
    if (v->type == VAL_BOOL)  return val_float((double)v->as.boolean);
    if (v->type == VAL_SPECT) return val_float((double)spect_collapse(v->as.spect));
    if (v->type == VAL_STR) {
        const char* s = v->as.string ? v->as.string : "";
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '\0') {
            interp_error(interp, 0, "tofloat(): cannot convert empty string to float");
            return NULL;
        }
        char* end;
        double result = strtod(s, &end);
        while (*end == ' ' || *end == '\t') end++;
        if (*end != '\0') {
            interp_error(interp, 0, "tofloat(): invalid literal for float: '%s'", v->as.string);
            return NULL;
        }
        return val_float(result);
    }
    interp_error(interp, 0, "tofloat(): cannot convert '%s' to float", val_type_name(v->type));
    return NULL;
}

/* sorted(list) — return a new sorted VAL_LIST */
NATIVE(sorted) {
    CHECK_ARGC(sorted, 1);
    if (args[0]->type != VAL_LIST) {
        interp_error(interp, 0, "sorted(): argument must be a list"); return NULL;
    }
    SpectList* src = args[0]->as.list;
    int n = src->length;
    if (n == 0) return val_list_new();

    /* determine sort mode */
    int all_num = 1, all_str = 1;
    for (int i = 0; i < n; i++) {
        ValType t = src->items[i]->type;
        if (t != VAL_INT && t != VAL_FLOAT && t != VAL_SPECT) all_num = 0;
        if (t != VAL_STR) all_str = 0;
    }

    /* working copy */
    Value** tmp = (Value**)malloc((size_t)n * sizeof(Value*));
    for (int i = 0; i < n; i++) tmp[i] = src->items[i];

    /* insertion sort */
    for (int i = 1; i < n; i++) {
        Value* key = tmp[i]; int j = i - 1;
        if (all_num) {
            double kv = (key->type == VAL_INT) ? (double)key->as.integer
                       :(key->type == VAL_FLOAT) ? key->as.number
                       : (double)spect_collapse(key->as.spect);
            while (j >= 0) {
                double cv = (tmp[j]->type == VAL_INT) ? (double)tmp[j]->as.integer
                           :(tmp[j]->type == VAL_FLOAT) ? tmp[j]->as.number
                           : (double)spect_collapse(tmp[j]->as.spect);
                if (cv > kv) { tmp[j+1] = tmp[j]; j--; } else break;
            }
        } else if (all_str) {
            while (j >= 0 && strcmp(tmp[j]->as.string, key->as.string) > 0) {
                tmp[j+1] = tmp[j]; j--;
            }
        }
        tmp[j+1] = key;
    }
    Value* out = val_list_new();
    for (int i = 0; i < n; i++) val_list_append(out, tmp[i]);
    free(tmp);
    return out;
}

/* sum(list_or_array) */
NATIVE(sum_fn) {
    CHECK_ARGC(sum, 1);
    Value* v = args[0];
    if (v->type == VAL_ARRAY) {
        int64_t s = 0;
        for (size_t i = 0; i < v->as.array->length; i++)
            s += (int64_t)spect_collapse(sarray_get(v->as.array, i));
        return val_int(s);
    }
    if (v->type != VAL_LIST) {
        interp_error(interp, 0, "sum(): argument must be list or array"); return NULL;
    }
    SpectList* lst = v->as.list;
    int all_int = 1;
    int64_t isum = 0; double fsum = 0.0;
    for (int i = 0; i < lst->length; i++) {
        Value* item = lst->items[i];
        if (item->type == VAL_INT)        { isum += item->as.integer; fsum += (double)item->as.integer; }
        else if (item->type == VAL_FLOAT) { all_int = 0; fsum += item->as.number; }
        else if (item->type == VAL_SPECT) { int64_t c = (int64_t)spect_collapse(item->as.spect); isum += c; fsum += c; }
    }
    return all_int ? val_int(isum) : val_float(fsum);
}

/* enumerate(list) → [[0,item0],[1,item1],...] */
NATIVE(enumerate_fn) {
    CHECK_ARGC(enumerate, 1);
    if (args[0]->type != VAL_LIST) { interp_error(interp, 0, "enumerate(): needs a list"); return NULL; }
    SpectList* src = args[0]->as.list;
    Value* out = val_list_new();
    for (int i = 0; i < src->length; i++) {
        Value* pair = val_list_new();
        Value* idx  = val_int((int64_t)i);
        val_list_append(pair, idx); val_release(idx);
        val_list_append(pair, src->items[i]);
        val_list_append(out, pair); val_release(pair);
    }
    return out;
}

/* zip(l1, l2) → [[a0,b0],[a1,b1],...] */
NATIVE(zip_fn) {
    CHECK_ARGC(zip, 2);
    if (args[0]->type != VAL_LIST || args[1]->type != VAL_LIST) {
        interp_error(interp, 0, "zip(): both args must be lists"); return NULL;
    }
    SpectList* a = args[0]->as.list, *b = args[1]->as.list;
    int n = (a->length < b->length) ? a->length : b->length;
    Value* out = val_list_new();
    for (int i = 0; i < n; i++) {
        Value* pair = val_list_new();
        val_list_append(pair, a->items[i]);
        val_list_append(pair, b->items[i]);
        val_list_append(out, pair); val_release(pair);
    }
    return out;
}

/* call_value — invoke either a VAL_NATIVE or VAL_FUNC with given args */
static Value* call_value(Interpreter* interp, Value* fn, Value** fargs, int fargc) {
    if (fn->type == VAL_NATIVE) return fn->as.native(interp, fargs, fargc);
    if (fn->type == VAL_FUNC)   return call_func(interp, fn, fargs, fargc, 0);
    interp_error(interp, 0, "expected a callable (function or lambda)");
    return NULL;
}

/* map(fn, list) — apply fn to each element, return new list.
 * F.5: If fn has @parallel decorator, dispatches to spectra_parallel_map(). */
NATIVE(map_fn) {
    CHECK_ARGC(map, 2);
    if (args[0]->type != VAL_NATIVE && args[0]->type != VAL_FUNC) {
        interp_error(interp, 0, "map(): first arg must be a function"); return NULL;
    }
    if (args[1]->type != VAL_LIST) {
        interp_error(interp, 0, "map(): second arg must be a list"); return NULL;
    }

    /* F.5: Check if function has @parallel decorator. */
    int is_parallel = 0;
    if (args[0]->type == VAL_FUNC) {
        ASTNode* fnode = args[0]->as.func.body; /* ND_FUNC_DEF node */
        if (fnode) {
            for (int di = 0; di < fnode->as.func_def.dec_count; di++) {
                if (strcmp(fnode->as.func_def.decorators[di], "parallel") == 0) {
                    is_parallel = 1;
                    break;
                }
            }
        }
    }

    if (is_parallel && spectra_parallel_available()) {
        /* Parallel dispatch — each element runs in its own thread. */
        Value* result = spectra_parallel_map(interp, args[0], args[1]);
        if (result) return result;
        /* On failure, fall through to sequential (error already set). */
        if (interp->signal == SIG_ERROR) return NULL;
    }

    /* Sequential path (also used as fallback). */
    SpectList* src = args[1]->as.list;
    Value* out = val_list_new();
    for (int i = 0; i < src->length; i++) {
        Value* r = call_value(interp, args[0], &src->items[i], 1);
        if (!r) { val_release(out); return NULL; }
        val_list_append(out, r); val_release(r);
    }
    return out;
}

/* filter(fn, list) — keep elements where fn returns truthy */
NATIVE(filter_fn) {
    CHECK_ARGC(filter, 2);
    if (args[0]->type != VAL_NATIVE && args[0]->type != VAL_FUNC) {
        interp_error(interp, 0, "filter(): first arg must be a function"); return NULL;
    }
    if (args[1]->type != VAL_LIST) {
        interp_error(interp, 0, "filter(): second arg must be a list"); return NULL;
    }
    SpectList* src = args[1]->as.list;
    Value* out = val_list_new();
    for (int i = 0; i < src->length; i++) {
        Value* r = call_value(interp, args[0], &src->items[i], 1);
        if (!r) { val_release(out); return NULL; }
        int keep = val_truthy(r); val_release(r);
        if (keep) val_list_append(out, src->items[i]);
    }
    return out;
}

/* reduce(fn, list, initial?) — left fold */
NATIVE(reduce_fn) {
    CHECK_ARGC(reduce, 2);
    if (args[0]->type != VAL_NATIVE && args[0]->type != VAL_FUNC) {
        interp_error(interp, 0, "reduce(): first arg must be a function"); return NULL;
    }
    if (args[1]->type != VAL_LIST) {
        interp_error(interp, 0, "reduce(): second arg must be a list"); return NULL;
    }
    SpectList* src = args[1]->as.list;
    Value* acc = NULL;
    int start = 0;
    if (argc >= 3) {
        acc = val_retain(args[2]);
    } else if (src->length > 0) {
        acc = val_retain(src->items[0]);
        start = 1;
    } else {
        interp_error(interp, 0, "reduce(): empty list with no initial value");
        return NULL;
    }
    for (int i = start; i < src->length; i++) {
        Value* pair[2] = { acc, src->items[i] };
        Value* r = call_value(interp, args[0], pair, 2);
        val_release(acc);
        if (!r) return NULL;
        acc = r;
    }
    return acc;
}

/* any(iterable) — true if any element is truthy */
NATIVE(any_fn) {
    CHECK_ARGC(any, 1);
    if (args[0]->type == VAL_LIST) {
        SpectList* lst = args[0]->as.list;
        for (int i = 0; i < lst->length; i++) {
            if (val_truthy(lst->items[i])) return val_bool(1);
        }
        return val_bool(0);
    }
    if (args[0]->type == VAL_ARRAY) {
        SpectArray* arr = args[0]->as.array;
        for (size_t i = 0; i < arr->length; i++) {
            if (spect_collapse(sarray_get(arr, i)) != 0) return val_bool(1);
        }
        return val_bool(0);
    }
    interp_error(interp, 0, "any(): argument must be a list or array");
    return NULL;
}

/* all(iterable) — true if all elements are truthy */
NATIVE(all_fn) {
    CHECK_ARGC(all, 1);
    if (args[0]->type == VAL_LIST) {
        SpectList* lst = args[0]->as.list;
        for (int i = 0; i < lst->length; i++) {
            if (!val_truthy(lst->items[i])) return val_bool(0);
        }
        return val_bool(1);
    }
    if (args[0]->type == VAL_ARRAY) {
        SpectArray* arr = args[0]->as.array;
        for (size_t i = 0; i < arr->length; i++) {
            if (spect_collapse(sarray_get(arr, i)) == 0) return val_bool(0);
        }
        return val_bool(1);
    }
    interp_error(interp, 0, "all(): argument must be a list or array");
    return NULL;
}

/* flatten(list_of_lists) — flatten one level */
NATIVE(flatten_fn) {
    CHECK_ARGC(flatten, 1);
    if (args[0]->type != VAL_LIST) {
        interp_error(interp, 0, "flatten(): argument must be a list"); return NULL;
    }
    SpectList* outer = args[0]->as.list;
    Value* out = val_list_new();
    for (int i = 0; i < outer->length; i++) {
        Value* inner = outer->items[i];
        if (inner->type == VAL_LIST) {
            SpectList* lst = inner->as.list;
            for (int j = 0; j < lst->length; j++) {
                val_list_append(out, lst->items[j]);
            }
        } else {
            val_list_append(out, inner);
        }
    }
    return out;
}

/* format(val, spec) — basic number formatting */
/* format(value, spec) — apply a printf/Python-style numeric format spec.
 *
 * spec accepts either:
 *   - a printf conversion with a leading '%' (e.g. "%.2f", "%08.3f", "%x")
 *   - a Python-style mini-spec WITHOUT '%' (e.g. ".2f", "10.2f", "05d", "x")
 *     which is translated by prepending '%'.
 *
 * The conversion letter selects the argument type:
 *   d i o x X c  -> integer    e E f F g G a A -> double    s -> string
 * Only ONE conversion is honored and the spec is sanitized (no '%n', no extra
 * conversions, bounded width/precision) so a hostile spec can't crash printf
 * or write past the buffer.  An empty/invalid spec falls back to a sensible
 * default ("%g" for float, "%lld" for int, val_to_string otherwise). */
NATIVE(format_fn) {
    CHECK_ARGC(format, 2);
    char* spec = val_to_string(args[1]);
    char buf[512];

    /* Build a sanitized single-conversion printf format into `pf`. */
    char pf[64];
    int  valid = 0;
    char conv = '\0';
    {
        const char* s = spec ? spec : "";
        /* Skip a single leading '%' if present; we add our own. */
        if (*s == '%') s++;
        /* Copy flags/width/precision chars, find the conversion letter. */
        size_t j = 0;
        pf[j++] = '%';
        const char* p = s;
        /* flags */
        while (*p && strchr("-+ 0#", *p) && j < sizeof(pf) - 8) pf[j++] = *p++;
        /* width (digits, capped) */
        int width = 0;
        while (*p >= '0' && *p <= '9' && j < sizeof(pf) - 8) {
            width = width * 10 + (*p - '0');
            if (width <= 400) pf[j++] = *p;   /* cap width so buf can't overflow */
            p++;
        }
        /* precision */
        if (*p == '.') {
            pf[j++] = '.';
            p++;
            int prec = 0;
            while (*p >= '0' && *p <= '9' && j < sizeof(pf) - 8) {
                prec = prec * 10 + (*p - '0');
                if (prec <= 100) pf[j++] = *p;
                p++;
            }
        }
        /* conversion letter */
        if (*p && strchr("diouxXeEfFgGaAcs", *p)) {
            conv = *p;
            /* integer conversions need the length modifier for int64_t */
            if (strchr("diouxXc", conv)) {
                pf[j++] = 'l'; pf[j++] = 'l';
            }
            pf[j++] = conv;
            pf[j] = '\0';
            /* Reject if anything (other than trailing spaces) remains -> avoids
             * smuggling a second conversion or stray '%'. */
            const char* q = p + 1;
            while (*q == ' ') q++;
            if (*q == '\0') valid = 1;
        }
    }

    if (valid) {
        if (strchr("diouxXc", conv)) {
            long long iv;
            if (args[0]->type == VAL_INT)        iv = (long long)args[0]->as.integer;
            else if (args[0]->type == VAL_FLOAT) iv = (long long)args[0]->as.number;
            else if (args[0]->type == VAL_BOOL)  iv = args[0]->as.boolean ? 1 : 0;
            else                                 iv = 0;
            snprintf(buf, sizeof(buf), pf, iv);
        } else if (strchr("eEfFgGaA", conv)) {
            double dv;
            if (args[0]->type == VAL_FLOAT)    dv = args[0]->as.number;
            else if (args[0]->type == VAL_INT) dv = (double)args[0]->as.integer;
            else                               dv = 0.0;
            snprintf(buf, sizeof(buf), pf, dv);
        } else { /* %s */
            char* s = val_to_string(args[0]);
            snprintf(buf, sizeof(buf), pf, s ? s : "");
            free(s);
        }
    } else {
        /* No usable spec — sensible default. */
        if (args[0]->type == VAL_FLOAT) snprintf(buf, sizeof(buf), "%g", args[0]->as.number);
        else if (args[0]->type == VAL_INT) snprintf(buf, sizeof(buf), "%lld", (long long)args[0]->as.integer);
        else { char* s = val_to_string(args[0]); strncpy(buf, s, sizeof(buf)-1); buf[sizeof(buf)-1] = '\0'; free(s); }
    }
    free(spec);
    return val_str(buf);
}

/* =========================================================
 * memory_save / memory_load — simple JSON key-value persistence
 * to "spectra_memory.json"
 * ========================================================= */

#define SPECTRA_MEMORY_FILE "spectra_memory.json"

/* Extremely lightweight JSON key-value store.
 * Format: {"key1":"val1","key2":"val2"}
 * Limitations: values must not contain '"' or '}'. Keys same.
 * Good enough for typical remember/recall use cases. */

/* Escape a value for safe storage inside the memory JSON file: backslash and
 * double-quote are backslash-escaped so values may contain '"' (e.g. nested
 * JSON from remember()).  Symmetric with mem_unescape. */
static char* mem_escape(const char* s) {
    size_t n = strlen(s);
    char* out = (char*)malloc(n * 2 + 1);
    size_t j = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\\' || s[i] == '"') out[j++] = '\\';
        out[j++] = s[i];
    }
    out[j] = '\0';
    return out;
}
/* Reverse mem_escape: every backslash escapes the following char literally. */
static char* mem_unescape(const char* s) {
    size_t n = strlen(s);
    char* out = (char*)malloc(n + 1);
    size_t j = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\\' && i + 1 < n) { out[j++] = s[i + 1]; i++; }
        else out[j++] = s[i];
    }
    out[j] = '\0';
    return out;
}

static void memory_save(const char* key, const char* value) {
    /* Read existing content */
    char* buf = NULL;
    size_t buf_len = 0;
    FILE* f = fopen(SPECTRA_MEMORY_FILE, "r");
    if (f) {
        fseek(f, 0, SEEK_END);
        long fsz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (fsz > 0) {
            buf = (char*)malloc((size_t)fsz + 1);
            size_t rn = fread(buf, 1, (size_t)fsz, f);
            buf[rn] = '\0';
            buf_len = rn;
        }
        fclose(f);
    }
    if (!buf || buf_len < 2) {
        free(buf);
        buf = strdup("{}");
        buf_len = 2;
    }

    /* Find if key already exists: search for "key": */
    char search_key[256];
    snprintf(search_key, sizeof(search_key), "\"%s\":", key);
    char* pos = strstr(buf, search_key);

    /* Build new content (value escaped so it may contain quotes/backslashes) */
    char* esc_val = mem_escape(value);
    char* new_entry = NULL;
    size_t new_entry_len = strlen(key) + strlen(esc_val) + 8;
    new_entry = (char*)malloc(new_entry_len);
    snprintf(new_entry, new_entry_len, "\"%s\":\"%s\"", key, esc_val);
    free(esc_val);

    char* new_buf = NULL;
    if (pos) {
        /* Replace existing value */
        /* pos points at "key": */
        char* val_start = pos + strlen(search_key);
        /* skip optional space */
        while (*val_start == ' ') val_start++;
        /* val_start should be at '"' */
        char* val_end = val_start;
        if (*val_end == '"') {
            val_end++;
            while (*val_end && *val_end != '"') {
                if (*val_end == '\\') val_end++;
                val_end++;
            }
            if (*val_end == '"') val_end++; /* skip closing '"' */
        }
        size_t prefix_len = (size_t)(pos - buf);
        size_t suffix_len = strlen(val_end);
        new_buf = (char*)malloc(prefix_len + strlen(new_entry) + suffix_len + 2);
        memcpy(new_buf, buf, prefix_len);
        new_buf[prefix_len] = '\0';
        strcat(new_buf, new_entry);
        strcat(new_buf, val_end);
    } else {
        /* Insert before closing '}' */
        size_t close_pos = buf_len - 1;
        while (close_pos > 0 && buf[close_pos] != '}') close_pos--;
        /* Check if there are existing entries */
        int has_entries = 0;
        for (size_t i = 1; i < close_pos; i++) {
            if (buf[i] != ' ' && buf[i] != '\n' && buf[i] != '\t') { has_entries = 1; break; }
        }
        new_buf = (char*)malloc(buf_len + strlen(new_entry) + 4);
        memcpy(new_buf, buf, close_pos);
        new_buf[close_pos] = '\0';
        if (has_entries) strcat(new_buf, ",");
        strcat(new_buf, new_entry);
        strcat(new_buf, "}");
    }
    free(new_entry);
    free(buf);

    f = fopen(SPECTRA_MEMORY_FILE, "w");
    if (f) { fputs(new_buf, f); fclose(f); }
    free(new_buf);
}

static char* memory_load(const char* key) {
    FILE* f = fopen(SPECTRA_MEMORY_FILE, "r");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz <= 0) { fclose(f); return NULL; }
    char* buf = (char*)malloc((size_t)fsz + 1);
    size_t rn = fread(buf, 1, (size_t)fsz, f);
    fclose(f);
    buf[rn] = '\0';

    char search_key[256];
    snprintf(search_key, sizeof(search_key), "\"%s\":\"", key);
    char* pos = strstr(buf, search_key);
    if (!pos) { free(buf); return NULL; }

    char* val_start = pos + strlen(search_key);
    char* val_end = val_start;
    while (*val_end && *val_end != '"') {
        if (*val_end == '\\') val_end++;
        val_end++;
    }
    size_t val_len = (size_t)(val_end - val_start);
    char* result = (char*)malloc(val_len + 1);
    memcpy(result, val_start, val_len);
    result[val_len] = '\0';
    free(buf);
    char* unesc = mem_unescape(result);   /* reverse mem_escape */
    free(result);
    return unesc;
}

/* =========================================================
 * remember(key, value) — persist key-value to spectra_memory.json
 * ========================================================= */

extern char*  spectra_json_stringify(Value* v);
extern Value* spectra_json_parse(const char* s);

NATIVE(remember_fn) {
    CHECK_ARGC(remember, 2);
    char* k = val_to_string(args[0]);
    /* Serialize as JSON so recall() can reconstruct the original value
     * (lists, maps, numbers) instead of getting back a flat string. */
    char* v = spectra_json_stringify(args[1]);
    if (!v) v = val_to_string(args[1]);   /* fallback */
    memory_save(k, v);
    free(k); free(v);
    return val_null();
}

/* =========================================================
 * recall(key) — retrieve value from spectra_memory.json
 * ========================================================= */

NATIVE(recall_fn) {
    CHECK_ARGC(recall, 1);
    char* k = val_to_string(args[0]);
    char* v = memory_load(k);
    free(k);
    if (!v) return val_null();
    /* Try to parse the stored JSON back into a value (round-trips lists/maps/
     * numbers).  If it isn't valid JSON (legacy plain-string data), return it
     * as a string for backward compatibility. */
    Value* parsed = spectra_json_parse(v);
    if (parsed) { free(v); return parsed; }
    return val_str_own(v);
}

/* =========================================================
 * broadcast(message) — send a message via cortex or fallback to print
 * ========================================================= */

NATIVE(broadcast) {
    CHECK_ARGC(broadcast, 1);
    char* msg = val_to_string(args[0]);

    Value* send_fn  = env_get(interp->current_env, "cortex_feed");
    Value* key_val  = env_get(interp->current_env, "__agent_key__");
    if (!key_val) key_val = env_get(interp->current_env, "key");

    int sent = 0;
    if (send_fn && send_fn->type == VAL_NATIVE &&
        key_val  && key_val->type == VAL_STR   &&
        key_val->as.string && key_val->as.string[0]) {
        Value* msg_val = val_str(msg);
        Value* send_args[2] = { val_retain(key_val), msg_val };
        Value* r = send_fn->as.native(interp, send_args, 2);
        val_release(send_args[0]); val_release(msg_val);
        if (r) { val_release(r); sent = 1; }
        if (interp->signal == SIG_ERROR) interp->signal = SIG_NONE;
    }
    if (!sent) {
        printf("[broadcast] %s\n", msg);
    }
    free(msg);
    return val_null();
}

/* =========================================================
 * listen(cycles=1) — poll cortex for unread messages
 * ========================================================= */

static Value* builtin_listen(Interpreter* interp, Value** args, int argc) {
    int cycles = (argc >= 1 && args[0]->type == VAL_INT)
                 ? (int)args[0]->as.integer : 1;
    if (cycles < 1) cycles = 1;
    if (cycles > 1000) cycles = 1000;

    Value* unread_fn = env_get(interp->current_env, "cortex_unread");
    Value* key_val   = env_get(interp->current_env, "__agent_key__");
    if (!key_val) key_val = env_get(interp->current_env, "key");

    if (!unread_fn || unread_fn->type != VAL_NATIVE ||
        !key_val   || key_val->type   != VAL_STR    ||
        !key_val->as.string || !key_val->as.string[0]) {
        return val_int(0);
    }

    /* Check for on_message handler */
    Value* on_msg_handler = env_get(interp->current_env, "__on_message__");

    int total = 0;
    for (int c = 0; c < cycles && interp->signal == SIG_NONE; c++) {
        Value* k_arg = val_retain(key_val);
        Value* msgs = unread_fn->as.native(interp, &k_arg, 1);
        val_release(k_arg);
        if (!msgs) break;

        if (msgs->type == VAL_LIST) {
            int n = msgs->as.list->length;
            total += n;
            for (int i = 0; i < n && interp->signal == SIG_NONE; i++) {
                Value* entry = val_list_get(msgs, i);
                if (!entry) continue;
                /* Dispatch to __on_message__ if available */
                if (on_msg_handler && on_msg_handler->type == VAL_USERDATA &&
                    strcmp(on_msg_handler->as.userdata.tag, "on_message_handler") == 0) {
                    ASTNode* h_node = (ASTNode*)on_msg_handler->as.userdata.ptr;
                    if (h_node) {
                        Env* outer = interp->current_env;
                        Env* h_scope = env_new(outer);
                        interp->current_env = h_scope;
                        if (h_node->as.on_handler.has_param &&
                            h_node->as.on_handler.param[0]) {
                            env_define(h_scope, h_node->as.on_handler.param, entry);
                        } else {
                            env_define(h_scope, "msg", entry);
                        }
                        for (int si = 0; si < h_node->as.on_handler.body.count &&
                             interp->signal == SIG_NONE; si++) {
                            interp_exec(interp, h_node->as.on_handler.body.items[si]);
                        }
                        interp->current_env = outer;
                        env_release(h_scope);
                        if (interp->signal == SIG_RETURN) interp->signal = SIG_NONE;
                    }
                } else if (on_msg_handler && on_msg_handler->type == VAL_NATIVE) {
                    Value* r = on_msg_handler->as.native(interp, &entry, 1);
                    if (r) val_release(r);
                } else {
                    val_print(entry); printf("\n");
                }
            }
        }
        val_release(msgs);
    }
    return val_int((int64_t)total);
}

/* =========================================================
 * typeof(x) — return type name string
 * ========================================================= */

NATIVE(typeof_fn) {
    CHECK_ARGC(typeof, 1);
    switch (args[0]->type) {
        case VAL_INT:            return val_str("int");
        case VAL_BIGINT:         return val_str("int");   /* bignum is transparently an int */
        case VAL_FLOAT:          return val_str("float");
        case VAL_STR:            return val_str("str");
        case VAL_BOOL:           return val_str("bool");
        case VAL_SPECT:          return val_str("spect");
        case VAL_NULL:           return val_str("null");
        case VAL_LIST:           return val_str("list");
        case VAL_MAP:            return val_str("dict");
        case VAL_FUNC:           return val_str("func");
        case VAL_NATIVE:         return val_str("func");
        case VAL_ARRAY:          return val_str("SpectArray");
        case VAL_MATRIX:         return val_str("SpectMatrix");
        default:                 return val_str("unknown");
    }
}

/* =========================================================
 * cast(type_name, value) — cast value to type
 * ========================================================= */

NATIVE(cast_fn) {
    CHECK_ARGC(cast, 2);
    char* tname = val_to_string(args[0]);
    Value* v = args[1];
    Value* result = NULL;

    if (strcmp(tname, "int") == 0) {
        if (v->type == VAL_INT)        result = val_retain(v);
        else if (v->type == VAL_FLOAT) result = val_int((int64_t)v->as.number);
        else if (v->type == VAL_BOOL)  result = val_int((int64_t)v->as.boolean);
        else if (v->type == VAL_STR)   result = val_int((int64_t)strtoll(v->as.string ? v->as.string : "0", NULL, 10));
        else                           result = val_int(0);
    } else if (strcmp(tname, "float") == 0) {
        if (v->type == VAL_FLOAT)      result = val_retain(v);
        else if (v->type == VAL_INT)   result = val_float((double)v->as.integer);
        else if (v->type == VAL_BOOL)  result = val_float((double)v->as.boolean);
        else if (v->type == VAL_STR)   result = val_float(strtod(v->as.string ? v->as.string : "0", NULL));
        else                           result = val_float(0.0);
    } else if (strcmp(tname, "str") == 0) {
        char* s = val_to_string(v);
        result = val_str_own(s);
    } else if (strcmp(tname, "bool") == 0) {
        result = val_bool(val_truthy(v));
    } else {
        result = val_retain(v);
    }

    free(tname);
    return result;
}

/* =========================================================
 * gaussian(center, spread) → VAL_SPECT (WAVE mode)
 * center and spread are in 0.0..1.0 scale (0=state0, 1.0=state9)
 * ========================================================= */

NATIVE(gaussian) {
    CHECK_ARGC(gaussian, 2);
    double center = ARG_FLOAT(0);
    double spread = ARG_FLOAT(1);
    if (spread <= 0.0) spread = 0.01;

    float weights[10];
    float sum = 0.0f;
    for (int i = 0; i < 10; i++) {
        double x = (double)i / 9.0;
        double diff = (x - center) / spread;
        weights[i] = (float)exp(-0.5 * diff * diff);
        sum += weights[i];
    }
    /* normalize */
    if (sum > 0.0f) {
        for (int i = 0; i < 10; i++) weights[i] /= sum;
    }
    return val_spect(spect_wave(weights));
}

/* gaussian_int(center, spread) — same but center/spread in 0-9 integer scale */
NATIVE(gaussian_int) {
    CHECK_ARGC(gaussian_int, 2);
    double center = ARG_FLOAT(0) / 9.0;
    double spread = ARG_FLOAT(1) / 9.0;
    if (spread <= 0.0) spread = 0.01;

    float weights[10];
    float sum = 0.0f;
    for (int i = 0; i < 10; i++) {
        double x = (double)i / 9.0;
        double diff = (x - center) / spread;
        weights[i] = (float)exp(-0.5 * diff * diff);
        sum += weights[i];
    }
    if (sum > 0.0f) {
        for (int i = 0; i < 10; i++) weights[i] /= sum;
    }
    return val_spect(spect_wave(weights));
}

/* =========================================================
 * wave_from_dict(dict_val) → VAL_SPECT (WAVE mode)
 *   Construct a Wave Specton from a {state: weight} dict.
 *   Keys must be integer-coercible 0..9; unknown states default to 0.
 *   Weights are clamped >= 0 and renormalized so they sum to 1.
 *   The brain-side aggregator uses this to build a Specton per
 *   federation response without falling back to gaussian_int.
 * ========================================================= */

NATIVE(wave_from_dict) {
    CHECK_ARGC(wave_from_dict, 1);
    if (args[0]->type != VAL_MAP) {
        interp_error(interp, 0, "wave_from_dict(): argument must be a dict");
        return val_null();
    }
    float weights[10] = {0};
    Value* keys = val_map_keys(args[0]);
    Value* vals = val_map_values(args[0]);
    if (keys->type == VAL_LIST && vals->type == VAL_LIST) {
        SpectList* klist = keys->as.list;
        SpectList* vlist = vals->as.list;
        int n = klist->length < vlist->length ? klist->length : vlist->length;
        for (int i = 0; i < n; i++) {
            /* Coerce key -> int 0..9.  Negative / out-of-range get
             * the (+10)%10 normalisation matching value_to_specton. */
            int state = 0;
            Value* k = klist->items[i];
            if      (k->type == VAL_INT)   state = (int)k->as.integer;
            else if (k->type == VAL_FLOAT) state = (int)k->as.number;
            else if (k->type == VAL_STR) {
                char* ks = val_to_string(k);
                state = ks ? atoi(ks) : 0;
                free(ks);
            }
            state = ((state % 10) + 10) % 10;
            /* Coerce weight -> float, clamp >= 0. */
            float w = 0.0f;
            Value* v = vlist->items[i];
            if      (v->type == VAL_FLOAT) w = (float)v->as.number;
            else if (v->type == VAL_INT)   w = (float)v->as.integer;
            if (w < 0.0f) w = 0.0f;
            if (w != w)   w = 0.0f;  /* NaN guard */
            weights[state] += w;
        }
    }
    val_release(keys);
    val_release(vals);
    /* Normalize.  If everything was zero, fall back to uniform so
     * the resulting Specton stays well-defined rather than degenerate. */
    float sum = 0.0f;
    for (int i = 0; i < 10; i++) sum += weights[i];
    if (sum > 0.0f) {
        for (int i = 0; i < 10; i++) weights[i] /= sum;
    } else {
        for (int i = 0; i < 10; i++) weights[i] = 0.1f;
    }
    return val_spect(spect_wave(weights));
}


/* =========================================================
 * discrete(dict_val) → VAL_MAP with "__discrete__" = true
 * ========================================================= */

NATIVE(discrete) {
    CHECK_ARGC(discrete, 1);
    if (args[0]->type != VAL_MAP) {
        interp_error(interp, 0, "discrete(): argument must be a dict");
        return NULL;
    }
    /* Build output map with all input entries + __discrete__ marker */
    Value* out = val_map_new();
    Value* marker = val_bool(1);
    val_map_set(out, "__discrete__", marker);
    val_release(marker);

    /* Copy all key-value pairs from input map */
    Value* keys = val_map_keys(args[0]);
    Value* vals = val_map_values(args[0]);
    if (keys->type == VAL_LIST && vals->type == VAL_LIST) {
        SpectList* klist = keys->as.list;
        SpectList* vlist = vals->as.list;
        int n = klist->length < vlist->length ? klist->length : vlist->length;
        for (int i = 0; i < n; i++) {
            char* k = val_to_string(klist->items[i]);
            val_map_set(out, k, vlist->items[i]);
            free(k);
        }
    }
    val_release(keys);
    val_release(vals);
    return out;
}

/* =========================================================
 * set_particles(n) — set particle count for object simulations
 * ========================================================= */

NATIVE(set_particles) {
    CHECK_ARGC(set_particles, 1);
    int n = ARG_INT(0);
    if (n < 1) n = 1;
    if (n > 10000) n = 10000;
    interp->n_particles = n;
    return val_null();
}

/* =========================================================
 * entropy(specton) → float
 *   Shannon entropy of a Specton's wave distribution.
 *   Fixed Spectons have entropy 0; Range/Wave have ≥ 0.
 * ========================================================= */

NATIVE(entropy) {
    CHECK_ARGC(entropy, 1);
    if (args[0]->type != VAL_SPECT) {
        interp_error(interp, 0, "entropy(): argument must be a Specton");
        return val_null();
    }
    return val_float((double)spect_entropy(args[0]->as.spect));
}

/* =========================================================
 * certain(specton, threshold?) → bool
 *   Returns true when the Specton's entropy is below `threshold`
 *   (default 0.3).  Use this for entropy-gated control flow:
 *     if certain(x): act_on(x)
 * ========================================================= */

NATIVE(certain) {
    if (argc < 1 || argc > 2) {
        interp_error(interp, 0,
            "certain(): expected 1 or 2 args (specton, [threshold])");
        return val_null();
    }
    if (args[0]->type != VAL_SPECT) {
        interp_error(interp, 0, "certain(): first arg must be a Specton");
        return val_null();
    }
    double threshold = 0.3;
    if (argc == 2) {
        if (args[1]->type == VAL_FLOAT)     threshold = args[1]->as.number;
        else if (args[1]->type == VAL_INT)  threshold = (double)args[1]->as.integer;
    }
    double e = (double)spect_entropy(args[0]->as.spect);
    return val_bool(e < threshold);
}

/* =========================================================
 * maybe(probability) → bool
 *   Returns true with the given probability (0.0..1.0).
 *   Probabilistic control flow:
 *     if maybe(0.7): rare_event()
 * ========================================================= */

NATIVE(maybe) {
    CHECK_ARGC(maybe, 1);
    double p = 0.5;
    if (args[0]->type == VAL_FLOAT)     p = args[0]->as.number;
    else if (args[0]->type == VAL_INT)  p = (double)args[0]->as.integer;
    else {
        interp_error(interp, 0, "maybe(): argument must be int or float");
        return val_null();
    }
    if (p <= 0.0) return val_bool(0);
    if (p >= 1.0) return val_bool(1);
    double r = (double)rand() / (double)RAND_MAX;
    return val_bool(r < p);
}

/* =========================================================
 * observe(specton) → int
 *   Sample a state from a Specton's distribution.  Same as the
 *   postfix '?' operator but callable as a regular function so
 *   it can be used in higher-order contexts (e.g. map).
 * ========================================================= */

NATIVE(observe_fn) {
    CHECK_ARGC(observe, 1);
    if (args[0]->type != VAL_SPECT) {
        interp_error(interp, 0, "observe(): argument must be a Specton");
        return val_null();
    }
    return val_int((int64_t)spect_observe(args[0]->as.spect));
}

/* =========================================================
 * collapse(specton) → int
 *   Collapse a Specton to its most-likely state.  Same as the
 *   postfix '~>' operator but callable as a regular function.
 * ========================================================= */

NATIVE(collapse) {
    CHECK_ARGC(collapse, 1);
    if (args[0]->type != VAL_SPECT) {
        interp_error(interp, 0, "collapse(): argument must be a Specton");
        return val_null();
    }
    return val_int((int64_t)spect_collapse(args[0]->as.spect));
}

/* =========================================================
 * peak(specton) → int
 *   Most-probable state of a Specton (same as collapse for now).
 * ========================================================= */

NATIVE(peak) {
    CHECK_ARGC(peak, 1);
    if (args[0]->type != VAL_SPECT) {
        interp_error(interp, 0, "peak(): argument must be a Specton");
        return val_null();
    }
    return val_int((int64_t)spect_peak(args[0]->as.spect));
}

/* =========================================================
 * entangle(a, b) — D.10: register an entangled pair
 *
 * Assigns unique IDs to both Specton arguments, then registers
 * them as entangled.  From that point on, collapsing either one
 * via .collapse() will collapse the other to the same value.
 *
 * Because Specton values are copied into the interpreter's env,
 * we walk current_env (and parent scopes up to globals) looking
 * for VAL_SPECT entries whose Specton data matches each argument,
 * then write the assigned ID back into those env entries so the
 * ID persists after the function returns.
 * ========================================================= */

/* Helper: compare two Specton structs by mode + payload only (ignore id). */
static int specton_data_eq(Specton a, Specton b) {
    if (a.mode != b.mode) return 0;
    switch (a.mode) {
        case SPECT_FIXED: return a.data.fixed_val == b.data.fixed_val;
        case SPECT_RANGE:
            return a.data.range.lo == b.data.range.lo &&
                   a.data.range.hi == b.data.range.hi;
        case SPECT_WAVE:
            for (int i = 0; i < SPECT_STATES; i++) {
                float diff = a.data.wave[i] - b.data.wave[i];
                if (diff < -1e-6f || diff > 1e-6f) return 0;
            }
            return 1;
    }
    return 0;
}

/* Walk env chain and assign `new_id` to every VAL_SPECT whose data matches `target`. */
static void entangle_assign_id_in_env(Env* env, Env* globals, Specton target, int new_id) {
    /* Walk from innermost scope outward, stop at or after globals. */
    for (Env* e = env; e != NULL; e = e->parent) {
        for (int bi = 0; bi < ENV_BUCKETS; bi++) {
            for (EnvEntry* ee = e->buckets[bi]; ee; ee = ee->next) {
                if (!ee->val || ee->val->type != VAL_SPECT) continue;
                if (specton_data_eq(ee->val->as.spect, target)) {
                    ee->val->as.spect.id = new_id;
                }
            }
        }
        if (e == globals) break;
    }
}

NATIVE(entangle) {
    if (argc != 2) {
        interp_error(interp, 0, "entangle() expects exactly 2 arguments");
        return val_null();
    }
    if (args[0]->type != VAL_SPECT || args[1]->type != VAL_SPECT) {
        interp_error(interp, 0, "entangle() arguments must be Spectons");
        return val_null();
    }

    Specton sa = args[0]->as.spect;
    Specton sb = args[1]->as.spect;

    /* If either already has an ID, reuse it; otherwise assign a fresh one. */
    int id_a = (sa.id > 0) ? sa.id : 0;
    int id_b = (sb.id > 0) ? sb.id : 0;

    if (id_a == 0) { id_a = spect_assign_id(&sa); }
    if (id_b == 0) { id_b = spect_assign_id(&sb); }

    /* Write IDs back into every matching env slot. */
    entangle_assign_id_in_env(interp->current_env, interp->globals, args[0]->as.spect, id_a);
    entangle_assign_id_in_env(interp->current_env, interp->globals, args[1]->as.spect, id_b);

    /* Register the entangled pair. */
    spect_entangle(id_a, id_b);

    return val_null();
}

/* =========================================================
 * wave_print_bar(s) — ASCII bar chart of a Specton wave
 * ========================================================= */

NATIVE(wave_print_bar) {
    CHECK_ARGC(wave_print_bar, 1);
    if (args[0]->type != VAL_SPECT) {
        printf("wave_print_bar: not a wave Specton\n");
        return val_null();
    }
    Specton s = args[0]->as.spect;
    if (s.mode != SPECT_WAVE) {
        printf("wave_print_bar: not a wave Specton\n");
        return val_null();
    }

    /* Print header showing all weights */
    printf("Wave [");
    for (int i = 0; i < 10; i++) {
        if (i > 0) printf(" ");
        printf("%.2f", (double)s.data.wave[i]);
    }
    printf("]\n");

    /* Bar chart: max width = 38 chars */
    #define BAR_WIDTH 38
    /* Find max weight for scaling */
    float max_w = 0.0f;
    for (int i = 0; i < 10; i++) {
        if (s.data.wave[i] > max_w) max_w = s.data.wave[i];
    }
    if (max_w <= 0.0f) max_w = 1.0f;

    for (int i = 0; i < 10; i++) {
        float w = s.data.wave[i];
        int filled = (int)((w / max_w) * BAR_WIDTH + 0.5f);
        if (filled > BAR_WIDTH) filled = BAR_WIDTH;
        int empty = BAR_WIDTH - filled;

        printf("%2d |", i);
        /* filled blocks — UTF-8 for U+2588 FULL BLOCK is 0xE2 0x96 0x88 */
        for (int j = 0; j < filled; j++) printf("\xe2\x96\x88");
        /* empty blocks — UTF-8 for U+2591 LIGHT SHADE is 0xE2 0x96 0x91 */
        for (int j = 0; j < empty; j++) printf("\xe2\x96\x91");
        printf("  %.2f\n", (double)w);
    }
    #undef BAR_WIDTH
    return val_null();
}

/* =========================================================
 * StringBuilder — builtin constructor
 *
 * Returns a VAL_MAP with:
 *   "__type__"  → "StringBuilder"
 *   "__parts__" → [] (VAL_LIST of string parts)
 *
 * Methods are dispatched in interpreter.c and vm.c by checking
 * for __type__ == "StringBuilder" before the generic map methods.
 * ========================================================= */

NATIVE(string_builder_new) {
    (void)argc; (void)args;
    Value* obj = val_map_new();
    val_map_set(obj, "__type__",  val_str("StringBuilder"));
    val_map_set(obj, "__parts__", val_list_new());
    return obj;
}

/* =========================================================
 * SpectonDB() — probabilistic key-value store (D.12)
 *
 * Returns a VAL_MAP with:
 *   __type__  : "SpectonDB"
 *   __store__ : VAL_MAP  (string keys → VAL_SPECT values)
 *
 * Methods (set/get/sample/update/has/delete/keys/len/clear)
 * are dispatched via dispatch_spectondb_method() in interpreter.c
 * and vm.c.
 * ========================================================= */
NATIVE(spectondb_new) {
    (void)argc; (void)args;
    Value* store = val_map_new();
    Value* db    = val_map_new();
    val_map_set(db, "__type__",  val_str("SpectonDB"));
    val_map_set(db, "__store__", store);
    val_release(store);
    return db;
}

/* =========================================================
 * val_intern_stats — return intern table statistics as a map
 * ========================================================= */
NATIVE(intern_stats) {
    (void)args; (void)argc;
    (void)interp;
    long long hits = 0, misses = 0, size = 0;
    val_intern_get_stats(&hits, &misses, &size);
    Value* m = val_map_new();
    val_map_set(m, "hits",   val_int((int64_t)hits));
    val_map_set(m, "misses", val_int((int64_t)misses));
    val_map_set(m, "size",   val_int((int64_t)size));
    return m;
}

/* =========================================================
 * intern(s) — return the canonical interned VAL_STR for s.
 *
 * SPECTRA already interns short strings (<= INTERN_MAX_LEN) inside
 * val_str (F.4), so repeated intern("predator") returns the same
 * canonical Value*.  This exposes that table for cheap dedupe of
 * millions of concept names.  Longer strings simply round-trip
 * through val_str (a fresh copy) — still correct, just not deduped.
 * ========================================================= */
NATIVE(intern) {
    CHECK_ARGC(intern, 1);
    if (args[0]->type == VAL_STR && args[0]->as.string)
        return val_str(args[0]->as.string);
    /* Coerce non-strings to their string form, then intern that. */
    char* s = val_to_string(args[0]);
    Value* r = val_str(s ? s : "");
    free(s);
    return r;
}

/* =========================================================
 * __fed_stub_warn__ — prints a one-time VM-mode stub warning for
 * federated ask() expressions compiled in VM (bytecode) mode.
 * Called automatically by the compiler-emitted preamble.
 * ========================================================= */
NATIVE(fed_stub_warn) {
    (void)interp; (void)args; (void)argc;
    fprintf(stderr,
        "[VM] federated: stubbed (network runtime not available in VM mode; "
        "use 'spectra run' for live federation)\n");
    return val_null();
}

/* =========================================================
 * SpectonField — D.7  multi-dimensional grid of Spectons
 *
 * SpectonField(w)      → 1-D field of w cells
 * SpectonField(w, h)   → 2-D w×h field
 *
 * Stored as a VAL_MAP:
 *   __type__  : "SpectonField"
 *   __w__     : VAL_INT  (width)
 *   __h__     : VAL_INT  (height, 1 for 1-D)
 *   __cells__ : VAL_LIST of w*h VAL_SPECT, each gaussian(0.5,0.1)
 * ========================================================= */

/* Helper: create a default gaussian(0.5,0.1) Specton as a VAL_SPECT Value */
static Value* spectonfield_default_cell(void) {
    float weights[10];
    float sum = 0.0f;
    double center = 0.5, spread = 0.1;
    for (int i = 0; i < 10; i++) {
        double x = (double)i / 9.0;
        double diff = (x - center) / spread;
        weights[i] = (float)exp(-0.5 * diff * diff);
        sum += weights[i];
    }
    if (sum > 0.0f) for (int i = 0; i < 10; i++) weights[i] /= sum;
    return val_spect(spect_wave(weights));
}

NATIVE(spectonfield) {
    int w = 1, h = 1;
    if (argc >= 1) w = ARG_INT(0);
    if (argc >= 2) h = ARG_INT(1);
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    int total = w * h;

    Value* cells = val_list_new();
    for (int i = 0; i < total; i++) {
        Value* cell = spectonfield_default_cell();
        val_list_append(cells, cell);
        val_release(cell);
    }

    Value* obj = val_map_new();
    Value* vtype = val_str("SpectonField");
    Value* vw    = val_int((int64_t)w);
    Value* vh    = val_int((int64_t)h);
    val_map_set(obj, "__type__",  vtype);
    val_map_set(obj, "__w__",     vw);
    val_map_set(obj, "__h__",     vh);
    val_map_set(obj, "__cells__", cells);
    val_release(vtype); val_release(vw); val_release(vh); val_release(cells);
    return obj;
}

/* spectonfield_from_json(str) — static constructor that parses a JSON-ish string
 * Format: {"w":N,"h":M,"cells":[...]}
 * Each cell is one of:
 *   {"mode":"fixed","val":V}
 *   {"mode":"range","lo":L,"hi":H}
 *   {"mode":"wave","weights":[w0,...,w9]}
 */
NATIVE(spectonfield_from_json) {
    if (argc < 1 || !args[0] || args[0]->type != VAL_STR) {
        interp_error(interp, 0, "SpectonField.from_json(): expected string argument");
        return NULL;
    }
    const char* s = args[0]->as.string ? args[0]->as.string : "{}";

    /* Extract w and h */
    int w = 1, h = 1;
    const char* p;
    p = strstr(s, "\"w\":");
    if (p) { p += 4; while (*p == ' ') p++; w = atoi(p); }
    p = strstr(s, "\"h\":");
    if (p) { p += 4; while (*p == ' ') p++; h = atoi(p); }
    if (w < 1) w = 1;
    if (h < 1) h = 1;

    /* Build cells list by parsing the "cells" array */
    Value* cells = val_list_new();
    const char* cells_start = strstr(s, "\"cells\":[");
    if (cells_start) {
        cells_start += 9; /* skip past "cells":[ */
        const char* cp = cells_start;
        while (*cp) {
            while (*cp == ' ' || *cp == '\n' || *cp == '\r' || *cp == '\t' || *cp == ',') cp++;
            if (*cp == ']' || *cp == '\0') break;
            if (*cp != '{') break;

            /* Find matching } */
            int depth = 0;
            const char* cstart = cp;
            const char* cend = cp;
            do {
                if (*cend == '{') depth++;
                else if (*cend == '}') depth--;
                cend++;
            } while (*cend && depth > 0);

            size_t obj_len = (size_t)(cend - cstart);
            char* cell_json = (char*)malloc(obj_len + 1);
            if (!cell_json) break;
            memcpy(cell_json, cstart, obj_len);
            cell_json[obj_len] = '\0';

            /* Determine mode */
            Specton sp = spect_wave_uniform();
            const char* mode_p = strstr(cell_json, "\"mode\":\"");
            if (mode_p) {
                mode_p += 8;
                if (strncmp(mode_p, "fixed", 5) == 0) {
                    const char* vp = strstr(cell_json, "\"val\":");
                    uint8_t val = 0;
                    if (vp) { vp += 6; while (*vp == ' ') vp++; val = (uint8_t)atoi(vp); }
                    sp = spect_fixed(val);
                } else if (strncmp(mode_p, "range", 5) == 0) {
                    const char* lop = strstr(cell_json, "\"lo\":");
                    const char* hip = strstr(cell_json, "\"hi\":");
                    uint8_t lo = 0, hi = 9;
                    if (lop) { lop += 5; while (*lop == ' ') lop++; lo = (uint8_t)atoi(lop); }
                    if (hip) { hip += 5; while (*hip == ' ') hip++; hi = (uint8_t)atoi(hip); }
                    sp = spect_range(lo, hi);
                } else if (strncmp(mode_p, "wave", 4) == 0) {
                    float wts[10] = {0};
                    const char* wp = strstr(cell_json, "\"weights\":[");
                    if (wp) {
                        wp += 11;
                        for (int wi = 0; wi < 10; wi++) {
                            while (*wp == ' ' || *wp == ',') wp++;
                            if (*wp == ']' || *wp == '\0') break;
                            wts[wi] = (float)atof(wp);
                            while (*wp && *wp != ',' && *wp != ']') wp++;
                        }
                    }
                    sp = spect_wave(wts);
                }
            }
            free(cell_json);

            Value* cell_val = val_spect(sp);
            val_list_append(cells, cell_val);
            val_release(cell_val);
            cp = cend;
        }
    }

    /* Pad or truncate to w*h cells */
    int total = w * h;
    SpectList* lst = cells->as.list;
    while (lst->length < total) {
        Value* defcell = spectonfield_default_cell();
        val_list_append(cells, defcell);
        val_release(defcell);
    }

    Value* obj = val_map_new();
    Value* vtype = val_str("SpectonField");
    Value* vw    = val_int((int64_t)w);
    Value* vh    = val_int((int64_t)h);
    val_map_set(obj, "__type__",  vtype);
    val_map_set(obj, "__w__",     vw);
    val_map_set(obj, "__h__",     vh);
    val_map_set(obj, "__cells__", cells);
    val_release(vtype); val_release(vw); val_release(vh); val_release(cells);
    return obj;
}

/* =========================================================
 * str_encode / str_decode (UTF-8 byte builtins)
 * ========================================================= */

/* str_encode(s) -> list of integer byte values */
NATIVE(str_encode) {
    (void)interp;
    if (argc < 1 || !args[0] || args[0]->type != VAL_STR)
        return val_list_new();
    const char* s = args[0]->as.string ? args[0]->as.string : "";
    Value* lst = val_list_new();
    while (*s) {
        Value* bv = val_int((int64_t)(unsigned char)*s);
        val_list_append(lst, bv);
        val_release(bv);
        s++;
    }
    return lst;
}

/* str_decode(list_of_ints) -> string */
NATIVE(str_decode) {
    (void)interp;
    if (argc < 1 || !args[0] || args[0]->type != VAL_LIST)
        return val_str("");
    SpectList* lst = args[0]->as.list;
    char* buf = (char*)malloc((size_t)lst->length + 1);
    if (!buf) return val_str("");
    for (int i = 0; i < lst->length; i++) {
        int64_t bval = (lst->items[i] && lst->items[i]->type == VAL_INT)
                       ? lst->items[i]->as.integer : 0;
        buf[i] = (char)(unsigned char)(bval & 0xFF);
    }
    buf[lst->length] = '\0';
    return val_str_own(buf);
}

/* =========================================================
 * builtin_run — event-loop entry point for async coroutines
 * run(coro): drive an async function or Future to completion and return
 *            the unwrapped result.
 *
 * Eager implementation: coroutines execute synchronously.
 *   - If coro is a VAL_FUNC with is_async: call it, unwrap the Future
 *   - If coro is a VAL_MAP with __type__ == "Future": unwrap __value__
 *   - Otherwise: return coro as-is
 * ========================================================= */

NATIVE(run) {
    CHECK_ARGC(run, 1);
    Value* coro = args[0];

    /* Case 1: already a Future map */
    if (coro->type == VAL_MAP) {
        Value* type_tag = val_map_get(coro, "__type__");
        if (type_tag && type_tag->type == VAL_STR &&
            strcmp(type_tag->as.string, "Future") == 0) {
            Value* inner = val_map_get(coro, "__value__");
            return inner ? val_retain(inner) : val_null();
        }
    }

    /* Case 2: an async VAL_FUNC — call it, then unwrap the resulting Future */
    if (coro->type == VAL_FUNC && coro->as.func.is_async) {
        Value* result = call_func(interp, coro, NULL, 0, 0);
        if (!result || interp->signal == SIG_ERROR) return result;
        /* call_func returns the raw return value; we need to check if it's a
         * Future (it won't be, because call_func doesn't wrap — eval_call wraps).
         * But run() bypasses eval_call, so we get the raw result directly.
         * Just return it as-is (already the plain value). */
        return result;
    }

    /* Case 3: a plain (non-async) VAL_FUNC — call it normally */
    if (coro->type == VAL_FUNC) {
        return call_func(interp, coro, NULL, 0, 0);
    }

    /* Case 4: anything else — return as-is */
    return val_retain(coro);
}

/* =========================================================
 * register_builtins — install everything into the global env
 * ========================================================= */

void register_builtins(Env* env) {
    env_define(env, "print",        val_native(builtin_print));
    env_define(env, "println",      val_native(builtin_println));
    env_define(env, "input",        val_native(builtin_input));
    env_define(env, "type",         val_native(builtin_type));
    env_define(env, "isinstance",   val_native(builtin_isinstance_fn));
    env_define(env, "int",          val_native(builtin_int_cast));
    env_define(env, "float",        val_native(builtin_float_cast));
    env_define(env, "str",          val_native(builtin_str_cast));
    env_define(env, "bool",         val_native(builtin_bool_cast));
    env_define(env, "len",          val_native(builtin_len));
    env_define(env, "range",        val_native(builtin_range));
    env_define(env, "zeros",        val_native(builtin_zeros));
    env_define(env, "ones",         val_native(builtin_ones));
    env_define(env, "raw_alloc",    val_native(builtin_raw_alloc));
    env_define(env, "raw_free",     val_native(builtin_raw_free));
    env_define(env, "random_wave",  val_native(builtin_random_wave));
    env_define(env, "fill",         val_native(builtin_fill));
    env_define(env, "sizeof",       val_native(builtin_sizeof_fn));
    env_define(env, "val_intern_stats", val_native(builtin_intern_stats));
    env_define(env, "intern",       val_native(builtin_intern));
    /* Math constants */
    env_define(env, "pi",           val_float(3.14159265358979323846));
    env_define(env, "tau",          val_float(6.28318530717958647692));
    env_define(env, "e",            val_float(2.71828182845904523536));
    env_define(env, "inf",          val_float(1.0 / 0.0));
    /* Math functions */
    env_define(env, "sqrt",         val_native(builtin_sqrt));
    env_define(env, "sin",          val_native(builtin_sin_fn));
    env_define(env, "cos",          val_native(builtin_cos_fn));
    env_define(env, "tan",          val_native(builtin_tan_fn));
    env_define(env, "atan2",        val_native(builtin_atan2_fn));
    env_define(env, "log",          val_native(builtin_log_fn));
    env_define(env, "log2",         val_native(builtin_log2_fn));
    env_define(env, "exp",          val_native(builtin_exp_fn));
    env_define(env, "round",        val_native(builtin_round_fn));
    env_define(env, "sign",         val_native(builtin_sign_fn));
    env_define(env, "abs",          val_native(builtin_abs_fn));
    env_define(env, "min",          val_native(builtin_min_fn));
    env_define(env, "max",          val_native(builtin_max_fn));
    env_define(env, "floor",        val_native(builtin_floor_fn));
    env_define(env, "ceil",         val_native(builtin_ceil_fn));
    env_define(env, "pow",          val_native(builtin_pow_fn));
    env_define(env, "entropy_sum",  val_native(builtin_entropy_sum));
    env_define(env, "collapse_all", val_native(builtin_collapse_all));
    env_define(env, "mean_entropy", val_native(builtin_mean_entropy));
    env_define(env, "seed",         val_native(builtin_seed));
    env_define(env, "exit",         val_native(builtin_exit_fn));
    env_define(env, "assert",       val_native(builtin_assert_fn));
    env_define(env, "list",         val_native(builtin_list_new));
    env_define(env, "dict",         val_native(builtin_dict_new));
    env_define(env, "tostr",        val_native(builtin_tostr));
    env_define(env, "toint",        val_native(builtin_toint));
    env_define(env, "tofloat",      val_native(builtin_tofloat));
    env_define(env, "sorted",       val_native(builtin_sorted));
    env_define(env, "sum",          val_native(builtin_sum_fn));
    env_define(env, "enumerate",    val_native(builtin_enumerate_fn));
    env_define(env, "zip",          val_native(builtin_zip_fn));
    env_define(env, "map",          val_native(builtin_map_fn));
    env_define(env, "filter",       val_native(builtin_filter_fn));
    env_define(env, "reduce",       val_native(builtin_reduce_fn));
    env_define(env, "any",          val_native(builtin_any_fn));
    env_define(env, "all",          val_native(builtin_all_fn));
    env_define(env, "flatten",      val_native(builtin_flatten_fn));
    env_define(env, "format",       val_native(builtin_format_fn));
    env_define(env, "listen",       val_native(builtin_listen));
    env_define(env, "broadcast",    val_native(builtin_broadcast));
    env_define(env, "remember",     val_native(builtin_remember_fn));
    env_define(env, "recall",       val_native(builtin_recall_fn));
    env_define(env, "typeof",        val_native(builtin_typeof_fn));
    env_define(env, "cast",          val_native(builtin_cast_fn));
    env_define(env, "gaussian",      val_native(builtin_gaussian));
    env_define(env, "gaussian_int",  val_native(builtin_gaussian_int));
    env_define(env, "discrete",      val_native(builtin_discrete));
    env_define(env, "wave_from_dict", val_native(builtin_wave_from_dict));
    env_define(env, "set_particles", val_native(builtin_set_particles));
    /* Specton-native control & introspection */
    env_define(env, "entropy",       val_native(builtin_entropy));
    env_define(env, "certain",       val_native(builtin_certain));
    env_define(env, "maybe",         val_native(builtin_maybe));
    env_define(env, "observe",       val_native(builtin_observe_fn));
    env_define(env, "collapse",      val_native(builtin_collapse));
    env_define(env, "peak",          val_native(builtin_peak));
    env_define(env, "entangle",      val_native(builtin_entangle));
    env_define(env, "wave_print_bar", val_native(builtin_wave_print_bar));
    env_define(env, "StringBuilder",  val_native(builtin_string_builder_new));
    env_define(env, "SpectonDB",      val_native(builtin_spectondb_new));
    env_define(env, "str_encode",      val_native(builtin_str_encode));
    env_define(env, "str_decode",      val_native(builtin_str_decode));
    /* D.7 SpectonField */
    env_define(env, "SpectonField",         val_native(builtin_spectonfield));
    env_define(env, "spectonfield_from_json", val_native(builtin_spectonfield_from_json));
    /* Fed-stub warning helper — called by VM-compiled federated ask() */
    env_define(env, "__fed_stub_warn__", val_native(builtin_fed_stub_warn));

    /* A.12 — async/await event loop entry point */
    env_define(env, "run",             val_native(builtin_run));

    /* Vectorised complex-wave natives (CWave) + domain helpers — all pure. */
    extern void wave_natives_register(Env* env);
    wave_natives_register(env);

    /* ---- Capability tagging for dangerous globals ----
     * Anything that touches the filesystem, network, OS process state,
     * cortex feed, raw memory, or persists across runs gets tagged here.
     * Pure math / data-manipulation natives stay untagged.              */
    cap_register(builtin_raw_alloc,   "ffi");
    cap_register(builtin_raw_free,    "ffi");
    cap_register(builtin_broadcast,   "cortex");
    cap_register(builtin_listen,      "cortex");
    cap_register(builtin_remember_fn, "memory");
    cap_register(builtin_recall_fn,   "memory");
    cap_register(builtin_exit_fn,     "exec");
}
