#include "value.h"
#include "env.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <inttypes.h>

/* =========================================================
 * Internal helpers
 * ========================================================= */

static Value* val_alloc(ValType t) {
    Value* v = (Value*)malloc(sizeof(Value));
    if (!v) {
        fprintf(stderr, "SPECTRA: out of memory in val_alloc\n");
        exit(1);
    }
    v->type      = t;
    v->ref_count = 1;
    return v;
}

/* Forward declaration so val_release can call it */
static void val_free(Value* v);

/* =========================================================
 * Constructors
 * ========================================================= */

Value* val_spect(Specton s) {
    Value* v = val_alloc(VAL_SPECT);
    v->as.spect = s;
    return v;
}

Value* val_int(int64_t n) {
    Value* v = val_alloc(VAL_INT);
    v->as.integer = n;
    return v;
}

Value* val_float(double f) {
    Value* v = val_alloc(VAL_FLOAT);
    v->as.number = f;
    return v;
}

Value* val_str(const char* s) {
    Value* v = val_alloc(VAL_STR);
    v->as.string = strdup(s ? s : "");
    if (!v->as.string) {
        fprintf(stderr, "SPECTRA: out of memory in val_str\n");
        exit(1);
    }
    return v;
}

Value* val_str_own(char* s) {
    Value* v = val_alloc(VAL_STR);
    v->as.string = s;
    return v;
}

Value* val_bool(int b) {
    Value* v = val_alloc(VAL_BOOL);
    v->as.boolean = b ? 1 : 0;
    return v;
}

Value* val_null(void) {
    Value* v = val_alloc(VAL_NULL);
    return v;
}

Value* val_array(SpectArray* arr) {
    Value* v = val_alloc(VAL_ARRAY);
    v->as.array = arr;
    return v;
}

Value* val_matrix(SpectMatrix* mat) {
    Value* v = val_alloc(VAL_MATRIX);
    v->as.matrix = mat;
    return v;
}

Value* val_native(NativeFn fn) {
    Value* v = val_alloc(VAL_NATIVE);
    v->as.native = fn;
    return v;
}

Value* val_userdata(void* ptr, const char* tag, void (*free_fn)(void*)) {
    Value* v = val_alloc(VAL_USERDATA);
    v->as.userdata.ptr     = ptr;
    v->as.userdata.free_fn = free_fn;
    strncpy(v->as.userdata.tag, tag ? tag : "userdata", 31);
    v->as.userdata.tag[31] = '\0';
    return v;
}

Value* val_func(const char* name, char** params, int nparams,
                ASTNode* body, Env* closure, int is_method) {
    Value* v = val_alloc(VAL_FUNC);

    /* Copy name (truncate safely) */
    strncpy(v->as.func.name, name ? name : "", 63);
    v->as.func.name[63] = '\0';

    /* Copy param names */
    v->as.func.param_count = nparams;
    if (nparams > 0 && params) {
        v->as.func.param_names = (char**)malloc(sizeof(char*) * (size_t)nparams);
        if (!v->as.func.param_names) {
            fprintf(stderr, "SPECTRA: out of memory in val_func\n");
            exit(1);
        }
        for (int i = 0; i < nparams; i++) {
            v->as.func.param_names[i] = strdup(params[i] ? params[i] : "");
            if (!v->as.func.param_names[i]) {
                fprintf(stderr, "SPECTRA: out of memory in val_func param\n");
                exit(1);
            }
        }
    } else {
        v->as.func.param_names = NULL;
    }

    v->as.func.body      = body;    /* borrowed — not freed by us */
    v->as.func.closure   = env_retain(closure);
    v->as.func.is_method = is_method;

    return v;
}

/* =========================================================
 * Reference counting
 * ========================================================= */

Value* val_retain(Value* v) {
    if (v) {
        v->ref_count++;
    }
    return v;
}

void val_release(Value* v) {
    if (!v) return;
    v->ref_count--;
    if (v->ref_count <= 0) {
        val_free(v);
    }
}

static void val_free(Value* v) {
    if (!v) return;

    switch (v->type) {
        case VAL_STR:
            free(v->as.string);
            break;

        case VAL_ARRAY:
            if (v->as.array) {
                sarray_free(v->as.array);
            }
            break;

        case VAL_MATRIX:
            if (v->as.matrix) {
                smat_free(v->as.matrix);
            }
            break;

        case VAL_FUNC:
            if (v->as.func.param_names) {
                for (int i = 0; i < v->as.func.param_count; i++) {
                    free(v->as.func.param_names[i]);
                }
                free(v->as.func.param_names);
            }
            /* body is borrowed — do not free */
            if (v->as.func.closure) {
                env_release(v->as.func.closure);
            }
            break;

        case VAL_STRUCT_INSTANCE:
            if (v->as.instance.field_names) {
                for (int i = 0; i < v->as.instance.field_count; i++) {
                    free(v->as.instance.field_names[i]);
                }
                free(v->as.instance.field_names);
            }
            if (v->as.instance.fields) {
                for (int i = 0; i < v->as.instance.field_count; i++) {
                    val_release(v->as.instance.fields[i]);
                }
                free(v->as.instance.fields);
            }
            if (v->as.instance.methods) {
                env_release(v->as.instance.methods);
            }
            break;

        case VAL_USERDATA:
            if (v->as.userdata.ptr && v->as.userdata.free_fn)
                v->as.userdata.free_fn(v->as.userdata.ptr);
            break;

        /* Types with no owned heap data */
        case VAL_SPECT:
        case VAL_INT:
        case VAL_FLOAT:
        case VAL_BOOL:
        case VAL_NULL:
        case VAL_NATIVE:
        case VAL_TYPE_COUNT:
        default:
            break;
    }

    free(v);
}

/* =========================================================
 * val_print
 * ========================================================= */

void val_print(Value* v) {
    if (!v) {
        printf("(null-ptr)");
        return;
    }
    switch (v->type) {
        case VAL_SPECT:
            spect_print(v->as.spect);
            break;
        case VAL_INT:
            printf("%" PRId64, v->as.integer);
            break;
        case VAL_FLOAT:
            printf("%g", v->as.number);
            break;
        case VAL_STR:
            printf("%s", v->as.string);
            break;
        case VAL_BOOL:
            printf("%s", v->as.boolean ? "true" : "false");
            break;
        case VAL_NULL:
            printf("null");
            break;
        case VAL_ARRAY:
            printf("[SpectArray len=%zu]",
                   v->as.array ? v->as.array->length : (size_t)0);
            break;
        case VAL_MATRIX:
            printf("[SpectMatrix %zu\xc3\x97%zu]",
                   v->as.matrix ? v->as.matrix->rows : (size_t)0,
                   v->as.matrix ? v->as.matrix->cols : (size_t)0);
            break;
        case VAL_FUNC:
            printf("<func %s>", v->as.func.name);
            break;
        case VAL_NATIVE:
            printf("<native fn>");
            break;
        case VAL_STRUCT_INSTANCE:
            printf("<%s>", v->as.instance.type_name);
            break;
        case VAL_USERDATA:
            printf("<%s>", v->as.userdata.tag);
            break;
        default:
            printf("<unknown value>");
            break;
    }
}

void val_println(Value* v) {
    val_print(v);
    printf("\n");
}

/* =========================================================
 * val_to_string
 * ========================================================= */

char* val_to_string(Value* v) {
    if (!v) {
        return strdup("(null-ptr)");
    }
    switch (v->type) {
        case VAL_SPECT:
            return spect_to_string(v->as.spect);

        case VAL_INT: {
            /* PRId64 can be at most 20 digits + sign + NUL */
            char* buf = (char*)malloc(32);
            if (buf) snprintf(buf, 32, "%" PRId64, v->as.integer);
            return buf;
        }

        case VAL_FLOAT: {
            char* buf = (char*)malloc(64);
            if (buf) snprintf(buf, 64, "%g", v->as.number);
            return buf;
        }

        case VAL_STR:
            return strdup(v->as.string);

        case VAL_BOOL:
            return strdup(v->as.boolean ? "true" : "false");

        case VAL_NULL:
            return strdup("null");

        case VAL_ARRAY: {
            char* buf = (char*)malloc(64);
            if (buf) snprintf(buf, 64, "[SpectArray len=%zu]",
                              v->as.array ? v->as.array->length : (size_t)0);
            return buf;
        }

        case VAL_MATRIX: {
            char* buf = (char*)malloc(64);
            if (buf) snprintf(buf, 64, "[SpectMatrix %zu\xc3\x97%zu]",
                              v->as.matrix ? v->as.matrix->rows : (size_t)0,
                              v->as.matrix ? v->as.matrix->cols : (size_t)0);
            return buf;
        }

        case VAL_FUNC: {
            char* buf = (char*)malloc(128);
            if (buf) snprintf(buf, 128, "<func %s>", v->as.func.name);
            return buf;
        }

        case VAL_NATIVE:
            return strdup("<native fn>");

        case VAL_STRUCT_INSTANCE: {
            char* buf = (char*)malloc(128);
            if (buf) snprintf(buf, 128, "<%s>", v->as.instance.type_name);
            return buf;
        }

        case VAL_USERDATA: {
            char* buf = (char*)malloc(64);
            if (buf) snprintf(buf, 64, "<%s>", v->as.userdata.tag);
            return buf;
        }

        default:
            return strdup("<unknown value>");
    }
}

/* =========================================================
 * val_truthy
 * ========================================================= */

int val_truthy(Value* v) {
    if (!v) return 0;
    switch (v->type) {
        case VAL_NULL:  return 0;
        case VAL_BOOL:  return v->as.boolean;
        case VAL_INT:   return v->as.integer != 0;
        case VAL_FLOAT: return v->as.number  != 0.0;
        case VAL_STR:   return v->as.string && strlen(v->as.string) > 0;
        case VAL_SPECT: return spect_collapse(v->as.spect) != 0;
        default:        return 1;
    }
}

/* =========================================================
 * val_equal
 * ========================================================= */

int val_equal(Value* a, Value* b) {
    if (!a && !b) return 1;
    if (!a || !b) return 0;

    /* Allow int == float and float == int numeric comparison */
    if (a->type == VAL_INT && b->type == VAL_FLOAT) {
        return (double)a->as.integer == b->as.number;
    }
    if (a->type == VAL_FLOAT && b->type == VAL_INT) {
        return a->as.number == (double)b->as.integer;
    }

    if (a->type != b->type) return 0;

    switch (a->type) {
        case VAL_INT:    return a->as.integer == b->as.integer;
        case VAL_FLOAT:  return a->as.number  == b->as.number;
        case VAL_STR:    return strcmp(a->as.string, b->as.string) == 0;
        case VAL_BOOL:   return a->as.boolean == b->as.boolean;
        case VAL_NULL:   return 1;  /* null == null */
        case VAL_SPECT:  return spect_eq(a->as.spect, b->as.spect);
        /* For all complex types, fall back to pointer equality */
        default:         return a == b;
    }
}

/* =========================================================
 * val_type_name
 * ========================================================= */

const char* val_type_name(ValType t) {
    switch (t) {
        case VAL_SPECT:           return "spect";
        case VAL_INT:             return "int";
        case VAL_FLOAT:           return "float";
        case VAL_STR:             return "str";
        case VAL_BOOL:            return "bool";
        case VAL_NULL:            return "null";
        case VAL_ARRAY:           return "array";
        case VAL_MATRIX:          return "matrix";
        case VAL_FUNC:            return "func";
        case VAL_NATIVE:          return "native";
        case VAL_STRUCT_INSTANCE: return "struct_instance";
        case VAL_USERDATA:        return "userdata";
        default:                  return "<unknown-type>";
    }
}
