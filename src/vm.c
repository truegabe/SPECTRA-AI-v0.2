/* vm.c — Bytecode virtual machine for the SPECTRA language */

#include "vm.h"
#include "compiler_bc.h"
#include "builtins.h"
#include "modules.h"
#include "interpreter.h"
#include "utf8.h"
#include "../runtime/specton.h"
#include "../runtime/tensor.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdarg.h>
#include <time.h>

/* =========================================================================
 * Forward declarations
 * ====================================================================== */

static int  vm_execute(VM* vm, Chunk* chunk, Env* call_env, Value** ret_out);
static Value* vm_call_func(VM* vm, Value* fn, Value** args, int argc, int line);

/* =========================================================================
 * Error helper
 * ====================================================================== */

static void vm_error(VM* vm, int line, const char* fmt, ...) {
    if (vm->had_error) return;
    vm->had_error   = 1;
    vm->error_line  = line;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(vm->error_msg, sizeof(vm->error_msg), fmt, ap);
    va_end(ap);
}

/* =========================================================================
 * Stack helpers
 * ====================================================================== */

static void vm_push(VM* vm, Value* v) {
    if (vm->sp >= VM_STACK_MAX) {
        vm_error(vm, 0, "stack overflow");
        if (v) val_release(v);
        return;
    }
    vm->stack[vm->sp++] = v; /* takes ownership of the reference */
}

static Value* vm_pop(VM* vm) {
    if (vm->sp <= 0) {
        vm_error(vm, 0, "stack underflow");
        return val_null();
    }
    return vm->stack[--vm->sp]; /* caller owns the returned reference */
}

static Value* vm_peek(VM* vm, int offset) {
    int idx = vm->sp - 1 - offset;
    if (idx < 0) {
        vm_error(vm, 0, "stack peek underflow");
        return val_null();
    }
    return vm->stack[idx]; /* borrowed — do NOT release */
}

/* =========================================================================
 * Arithmetic helpers — operate on Value*, return a new Value*
 * ====================================================================== */

static Value* arith_add(VM* vm, Value* a, Value* b, int line) {
    if (a->type == VAL_INT   && b->type == VAL_INT)
        return val_int(a->as.integer + b->as.integer);
    if (a->type == VAL_FLOAT || b->type == VAL_FLOAT) {
        double av = (a->type == VAL_FLOAT) ? a->as.number
                  : (a->type == VAL_INT)   ? (double)a->as.integer : 0.0;
        double bv = (b->type == VAL_FLOAT) ? b->as.number
                  : (b->type == VAL_INT)   ? (double)b->as.integer : 0.0;
        return val_float(av + bv);
    }
    if (a->type == VAL_SPECT && b->type == VAL_SPECT)
        /* D.9: wave superposition (element-wise add + normalize) */
        return val_spect(spect_spread(a->as.spect, b->as.spect));
    if (a->type == VAL_SPECT && (b->type == VAL_INT || b->type == VAL_FLOAT)) {
        /* D.9: amplify by scalar */
        float factor = (b->type == VAL_FLOAT) ? (float)b->as.number : (float)b->as.integer;
        return val_spect(spect_amplify(a->as.spect, factor));
    }
    if (b->type == VAL_SPECT && (a->type == VAL_INT || a->type == VAL_FLOAT)) {
        float factor = (a->type == VAL_FLOAT) ? (float)a->as.number : (float)a->as.integer;
        return val_spect(spect_amplify(b->as.spect, factor));
    }
    if (a->type == VAL_STR   && b->type == VAL_STR) {
        size_t la = strlen(a->as.string), lb = strlen(b->as.string);
        char* buf = (char*)malloc(la + lb + 1);
        if (!buf) { vm_error(vm, line, "out of memory"); return val_null(); }
        memcpy(buf, a->as.string, la);
        memcpy(buf + la, b->as.string, lb);
        buf[la + lb] = '\0';
        return val_str_own(buf);
    }
    vm_error(vm, line, "unsupported operand types for '+': %s + %s",
             val_type_name(a->type), val_type_name(b->type));
    return val_null();
}

static Value* arith_sub(VM* vm, Value* a, Value* b, int line) {
    if (a->type == VAL_INT   && b->type == VAL_INT)
        return val_int(a->as.integer - b->as.integer);
    if (a->type == VAL_FLOAT || b->type == VAL_FLOAT) {
        double av = (a->type == VAL_FLOAT) ? a->as.number : (double)a->as.integer;
        double bv = (b->type == VAL_FLOAT) ? b->as.number : (double)b->as.integer;
        return val_float(av - bv);
    }
    if (a->type == VAL_SPECT && b->type == VAL_SPECT)
        /* D.9: wave difference (max(0, a[i]-b[i]) + normalize) */
        return val_spect(spect_interfere(a->as.spect, b->as.spect));
    vm_error(vm, line, "unsupported operand types for '-': %s - %s",
             val_type_name(a->type), val_type_name(b->type));
    return val_null();
}

static Value* arith_mul(VM* vm, Value* a, Value* b, int line) {
    if (a->type == VAL_INT   && b->type == VAL_INT)
        return val_int(a->as.integer * b->as.integer);
    if (a->type == VAL_FLOAT || b->type == VAL_FLOAT) {
        double av = (a->type == VAL_FLOAT) ? a->as.number : (double)a->as.integer;
        double bv = (b->type == VAL_FLOAT) ? b->as.number : (double)b->as.integer;
        return val_float(av * bv);
    }
    if (a->type == VAL_SPECT && b->type == VAL_SPECT)
        /* D.9: element-wise product (wave resonance) */
        return val_spect(spect_resonate(a->as.spect, b->as.spect));
    if (a->type == VAL_SPECT && (b->type == VAL_INT || b->type == VAL_FLOAT)) {
        /* D.9: amplify by scalar */
        float factor = (b->type == VAL_FLOAT) ? (float)b->as.number : (float)b->as.integer;
        return val_spect(spect_amplify(a->as.spect, factor));
    }
    if (b->type == VAL_SPECT && (a->type == VAL_INT || a->type == VAL_FLOAT)) {
        float factor = (a->type == VAL_FLOAT) ? (float)a->as.number : (float)a->as.integer;
        return val_spect(spect_amplify(b->as.spect, factor));
    }
    vm_error(vm, line, "unsupported operand types for '*': %s * %s",
             val_type_name(a->type), val_type_name(b->type));
    return val_null();
}

static Value* arith_div(VM* vm, Value* a, Value* b, int line) {
    if (a->type == VAL_INT   && b->type == VAL_INT) {
        if (b->as.integer == 0) { vm_error(vm, line, "division by zero"); return val_null(); }
        return val_int(a->as.integer / b->as.integer);
    }
    if (a->type == VAL_FLOAT || b->type == VAL_FLOAT) {
        double av = (a->type == VAL_FLOAT) ? a->as.number : (double)a->as.integer;
        double bv = (b->type == VAL_FLOAT) ? b->as.number : (double)b->as.integer;
        if (bv == 0.0) { vm_error(vm, line, "division by zero"); return val_null(); }
        return val_float(av / bv);
    }
    if (a->type == VAL_SPECT && b->type == VAL_SPECT)
        return val_spect(spect_div(a->as.spect, b->as.spect));
    vm_error(vm, line, "unsupported operand types for '/': %s / %s",
             val_type_name(a->type), val_type_name(b->type));
    return val_null();
}

static Value* arith_mod(VM* vm, Value* a, Value* b, int line) {
    if (a->type == VAL_INT && b->type == VAL_INT) {
        if (b->as.integer == 0) { vm_error(vm, line, "modulo by zero"); return val_null(); }
        return val_int(a->as.integer % b->as.integer);
    }
    if (a->type == VAL_FLOAT || b->type == VAL_FLOAT) {
        double av = (a->type == VAL_FLOAT) ? a->as.number : (double)a->as.integer;
        double bv = (b->type == VAL_FLOAT) ? b->as.number : (double)b->as.integer;
        return val_float(fmod(av, bv));
    }
    vm_error(vm, line, "unsupported operand types for '%%': %s %% %s",
             val_type_name(a->type), val_type_name(b->type));
    return val_null();
}

static Value* arith_pow(VM* vm, Value* a, Value* b, int line) {
    double av, bv;
    if (a->type == VAL_INT)   av = (double)a->as.integer;
    else if (a->type == VAL_FLOAT) av = a->as.number;
    else { vm_error(vm, line, "unsupported type for '**': %s", val_type_name(a->type)); return val_null(); }
    if (b->type == VAL_INT)   bv = (double)b->as.integer;
    else if (b->type == VAL_FLOAT) bv = b->as.number;
    else { vm_error(vm, line, "unsupported type for '**': %s", val_type_name(b->type)); return val_null(); }
    return val_float(pow(av, bv));
}

static Value* arith_floor_div(VM* vm, Value* a, Value* b, int line) {
    if (a->type == VAL_INT && b->type == VAL_INT) {
        if (b->as.integer == 0) { vm_error(vm, line, "floor division by zero"); return val_null(); }
        int64_t q = a->as.integer / b->as.integer;
        /* Python-style: floor toward negative infinity */
        if ((a->as.integer ^ b->as.integer) < 0 && q * b->as.integer != a->as.integer)
            q--;
        return val_int(q);
    }
    if (a->type == VAL_FLOAT || b->type == VAL_FLOAT) {
        double av = (a->type == VAL_FLOAT) ? a->as.number : (double)a->as.integer;
        double bv = (b->type == VAL_FLOAT) ? b->as.number : (double)b->as.integer;
        if (bv == 0.0) { vm_error(vm, line, "floor division by zero"); return val_null(); }
        return val_float(floor(av / bv));
    }
    vm_error(vm, line, "unsupported operand types for '//': %s // %s",
             val_type_name(a->type), val_type_name(b->type));
    return val_null();
}

/* =========================================================================
 * Comparison helpers
 * ====================================================================== */

static int val_compare_lt(VM* vm, Value* a, Value* b, int line) {
    if (a->type == VAL_INT   && b->type == VAL_INT)
        return a->as.integer < b->as.integer;
    if (a->type == VAL_FLOAT || b->type == VAL_FLOAT) {
        double av = (a->type == VAL_FLOAT) ? a->as.number : (double)a->as.integer;
        double bv = (b->type == VAL_FLOAT) ? b->as.number : (double)b->as.integer;
        return av < bv;
    }
    if (a->type == VAL_STR && b->type == VAL_STR)
        return strcmp(a->as.string, b->as.string) < 0;
    if (a->type == VAL_SPECT && b->type == VAL_SPECT)
        return spect_lt(a->as.spect, b->as.spect);
    vm_error(vm, line, "unsupported operand types for '<': %s < %s",
             val_type_name(a->type), val_type_name(b->type));
    return 0;
}

static int val_compare_gt(VM* vm, Value* a, Value* b, int line) {
    if (a->type == VAL_INT   && b->type == VAL_INT)
        return a->as.integer > b->as.integer;
    if (a->type == VAL_FLOAT || b->type == VAL_FLOAT) {
        double av = (a->type == VAL_FLOAT) ? a->as.number : (double)a->as.integer;
        double bv = (b->type == VAL_FLOAT) ? b->as.number : (double)b->as.integer;
        return av > bv;
    }
    if (a->type == VAL_STR && b->type == VAL_STR)
        return strcmp(a->as.string, b->as.string) > 0;
    if (a->type == VAL_SPECT && b->type == VAL_SPECT)
        return spect_gt(a->as.spect, b->as.spect);
    vm_error(vm, line, "unsupported operand types for '>': %s > %s",
             val_type_name(a->type), val_type_name(b->type));
    return 0;
}

/* =========================================================================
 * OP_INDEX_GET — index into array / string / SpectArray
 * ====================================================================== */

static Value* vm_index_get(VM* vm, Value* obj, Value* idx, int line) {
    if (obj->type == VAL_ARRAY) {
        if (idx->type != VAL_INT) {
            vm_error(vm, line, "array index must be integer, got %s",
                     val_type_name(idx->type));
            return val_null();
        }
        SpectArray* arr = obj->as.array;
        int64_t i = idx->as.integer;
        if (i < 0) i += (int64_t)arr->length;
        if (i < 0 || (size_t)i >= arr->length) {
            vm_error(vm, line, "array index %lld out of range [0, %zu)",
                     (long long)i, arr->length);
            return val_null();
        }
        return val_spect(sarray_get(arr, (size_t)i));
    }

    if (obj->type == VAL_STR) {
        if (idx->type != VAL_INT) {
            vm_error(vm, line, "string index must be integer");
            return val_null();
        }
        int64_t i = idx->as.integer;
        size_t  len = strlen(obj->as.string);
        if (i < 0) i += (int64_t)len;
        if (i < 0 || (size_t)i >= len) {
            vm_error(vm, line, "string index %lld out of range", (long long)i);
            return val_null();
        }
        char buf[2] = { obj->as.string[i], '\0' };
        return val_str(buf);
    }

    if (obj->type == VAL_STRUCT_INSTANCE) {
        /* Allow integer index into fields */
        if (idx->type == VAL_INT) {
            int64_t i = idx->as.integer;
            if (i < 0 || i >= obj->as.instance.field_count) {
                vm_error(vm, line, "struct field index %lld out of range", (long long)i);
                return val_null();
            }
            return val_retain(obj->as.instance.fields[i]);
        }
        if (idx->type == VAL_STR) {
            for (int i = 0; i < obj->as.instance.field_count; i++) {
                if (strcmp(obj->as.instance.field_names[i], idx->as.string) == 0)
                    return val_retain(obj->as.instance.fields[i]);
            }
            vm_error(vm, line, "struct has no field '%s'", idx->as.string);
            return val_null();
        }
    }

    if (obj->type == VAL_LIST) {
        if (idx->type != VAL_INT) {
            vm_error(vm, line, "list index must be integer, got %s",
                     val_type_name(idx->type));
            return val_null();
        }
        SpectList* lst = obj->as.list;
        int64_t i = idx->as.integer;
        if (i < 0) i += (int64_t)lst->length;
        if (i < 0 || i >= (int64_t)lst->length) {
            vm_error(vm, line, "list index %lld out of range [0, %d)",
                     (long long)i, lst->length);
            return val_null();
        }
        return val_retain(lst->items[(int)i]);
    }

    if (obj->type == VAL_MAP) {
        const char* key = NULL;
        char tmp[64];
        if (idx->type == VAL_STR) {
            key = idx->as.string;
        } else if (idx->type == VAL_INT) {
            snprintf(tmp, sizeof(tmp), "%lld", (long long)idx->as.integer);
            key = tmp;
        }
        if (!key) {
            vm_error(vm, line, "map key must be string or integer");
            return val_null();
        }
        Value* v = val_map_get(obj, key);
        if (!v) {
            vm_error(vm, line, "key '%s' not found in map", key);
            return val_null();
        }
        return val_retain(v);
    }

    if (obj->type == VAL_MATRIX) {
        SpectMatrix* mat = obj->as.matrix;
        /* Integer row index: mat[i] → returns row as SpectArray */
        if (idx->type == VAL_INT) {
            size_t r = (size_t)idx->as.integer;
            if (r >= mat->rows) {
                vm_error(vm, line, "matrix row index %zu out of bounds (rows=%zu)", r, mat->rows);
                return val_null();
            }
            SpectArray* row_arr = sarray_alloc(mat->cols);
            for (size_t ci = 0; ci < mat->cols; ci++)
                sarray_set(row_arr, ci, smat_get(mat, r, ci));
            return val_array(row_arr);
        }
        /* VAL_LIST [r, c] form */
        if (idx->type == VAL_LIST && idx->as.list->length >= 2) {
            Value* rv = idx->as.list->items[0];
            Value* cv = idx->as.list->items[1];
            size_t r = (rv->type == VAL_INT) ? (size_t)rv->as.integer
                     : (size_t)spect_collapse(rv->type == VAL_SPECT ? rv->as.spect : spect_fixed(0));
            size_t c = (cv->type == VAL_INT) ? (size_t)cv->as.integer
                     : (size_t)spect_collapse(cv->type == VAL_SPECT ? cv->as.spect : spect_fixed(0));
            return val_spect(smat_get(mat, r, c));
        }
        /* SpectArray [r,c] legacy form */
        if (idx->type == VAL_ARRAY && idx->as.array->length >= 2) {
            size_t r = (size_t)spect_collapse(sarray_get(idx->as.array, 0));
            size_t c = (size_t)spect_collapse(sarray_get(idx->as.array, 1));
            return val_spect(smat_get(mat, r, c));
        }
        vm_error(vm, line, "matrix index must be integer row, [row, col] list, or SpectArray [r,c]");
        return val_null();
    }

    vm_error(vm, line, "cannot index type %s", val_type_name(obj->type));
    return val_null();
}

/* =========================================================================
 * OP_INDEX_SET — set element in array
 * ====================================================================== */

static void vm_index_set(VM* vm, Value* obj, Value* idx, Value* newval, int line) {
    if (obj->type == VAL_ARRAY) {
        if (idx->type != VAL_INT) {
            vm_error(vm, line, "array index must be integer");
            return;
        }
        SpectArray* arr = obj->as.array;
        int64_t i = idx->as.integer;
        if (i < 0) i += (int64_t)arr->length;
        if (i < 0 || (size_t)i >= arr->length) {
            vm_error(vm, line, "array index %lld out of range", (long long)i);
            return;
        }
        Specton s;
        if (newval->type == VAL_SPECT) s = newval->as.spect;
        else if (newval->type == VAL_INT) s = spect_fixed((uint8_t)(newval->as.integer & 9));
        else s = spect_fixed(0);
        sarray_set(arr, (size_t)i, s);
        return;
    }
    if (obj->type == VAL_STRUCT_INSTANCE) {
        if (idx->type == VAL_STR) {
            for (int i = 0; i < obj->as.instance.field_count; i++) {
                if (strcmp(obj->as.instance.field_names[i], idx->as.string) == 0) {
                    val_release(obj->as.instance.fields[i]);
                    obj->as.instance.fields[i] = val_retain(newval);
                    return;
                }
            }
            vm_error(vm, line, "struct has no field '%s'", idx->as.string);
            return;
        }
    }
    if (obj->type == VAL_LIST) {
        if (idx->type != VAL_INT) {
            vm_error(vm, line, "list index must be integer");
            return;
        }
        SpectList* lst = obj->as.list;
        int64_t i = idx->as.integer;
        if (i < 0) i += (int64_t)lst->length;
        if (i < 0 || i >= (int64_t)lst->length) {
            vm_error(vm, line, "list index %lld out of range", (long long)i);
            return;
        }
        val_list_set(obj, (int)i, newval);
        return;
    }
    if (obj->type == VAL_MAP) {
        const char* key = NULL;
        char tmp[64];
        if (idx->type == VAL_STR) {
            key = idx->as.string;
        } else if (idx->type == VAL_INT) {
            snprintf(tmp, sizeof(tmp), "%lld", (long long)idx->as.integer);
            key = tmp;
        }
        if (!key) {
            vm_error(vm, line, "map key must be string or integer");
            return;
        }
        val_map_set(obj, key, newval);
        return;
    }
    if (obj->type == VAL_MATRIX) {
        if (idx->type != VAL_ARRAY || idx->as.array->length < 2) {
            vm_error(vm, line, "matrix index must be [row, col]");
            return;
        }
        size_t r = (size_t)spect_collapse(sarray_get(idx->as.array, 0));
        size_t c = (size_t)spect_collapse(sarray_get(idx->as.array, 1));
        Specton s;
        if      (newval->type == VAL_SPECT) s = newval->as.spect;
        else if (newval->type == VAL_INT)   s = spect_fixed((uint8_t)(newval->as.integer & 9));
        else                                s = spect_fixed(0);
        smat_set(obj->as.matrix, r, c, s);
        return;
    }
    vm_error(vm, line, "cannot index-set type %s", val_type_name(obj->type));
}

/* =========================================================================
 * OP_GET_ATTR / OP_SET_ATTR
 * ====================================================================== */

static Value* vm_get_attr(VM* vm, Value* obj, const char* attr, int line) {
    if (obj->type == VAL_STRUCT_INSTANCE) {
        /* Check fields */
        for (int i = 0; i < obj->as.instance.field_count; i++) {
            if (strcmp(obj->as.instance.field_names[i], attr) == 0)
                return val_retain(obj->as.instance.fields[i]);
        }
        /* Check methods */
        Value* meth = env_get(obj->as.instance.methods, attr);
        if (meth) return val_retain(meth);
        vm_error(vm, line, "struct '%s' has no attribute '%s'",
                 obj->as.instance.type_name, attr);
        return val_null();
    }
    if (obj->type == VAL_SPECT) {
        /* Expose a few Specton attributes */
        if (strcmp(attr, "mode") == 0) {
            if (spect_is_fixed(obj->as.spect))  return val_str("fixed");
            if (spect_is_range(obj->as.spect))  return val_str("range");
            return val_str("wave");
        }
        if (strcmp(attr, "peak") == 0)    return val_int((int64_t)spect_peak(obj->as.spect));
        if (strcmp(attr, "entropy") == 0) return val_float((double)spect_entropy(obj->as.spect));
        vm_error(vm, line, "Specton has no attribute '%s'", attr);
        return val_null();
    }
    if (obj->type == VAL_ARRAY) {
        if (strcmp(attr, "length") == 0 || strcmp(attr, "len") == 0)
            return val_int((int64_t)obj->as.array->length);
        vm_error(vm, line, "SpectArray has no attribute '%s'", attr);
        return val_null();
    }
    if (obj->type == VAL_MATRIX) {
        if (strcmp(attr, "rows") == 0) return val_int((int64_t)obj->as.matrix->rows);
        if (strcmp(attr, "cols") == 0) return val_int((int64_t)obj->as.matrix->cols);
        if (strcmp(attr, "shape") == 0) {
            Value* lst = val_list_new();
            Value* r = val_int((int64_t)obj->as.matrix->rows);
            Value* c = val_int((int64_t)obj->as.matrix->cols);
            val_list_append(lst, r); val_list_append(lst, c);
            val_release(r); val_release(c);
            return lst;
        }
        vm_error(vm, line, "SpectMatrix has no attribute '%s'", attr);
        return val_null();
    }
    /* Module / namespace maps: attr access looks up the key in the map.
     * This enables math.pi, math.e, random.seed etc.                       */
    if (obj->type == VAL_MAP) {
        Value* v = val_map_get(obj, attr);
        if (v) return val_retain(v);
        vm_error(vm, line, "namespace has no attribute '%s'", attr);
        return val_null();
    }
    vm_error(vm, line, "type %s has no attributes", val_type_name(obj->type));
    return val_null();
}

static void vm_set_attr(VM* vm, Value* obj, const char* attr, Value* newval, int line) {
    if (obj->type == VAL_STRUCT_INSTANCE) {
        for (int i = 0; i < obj->as.instance.field_count; i++) {
            if (strcmp(obj->as.instance.field_names[i], attr) == 0) {
                val_release(obj->as.instance.fields[i]);
                obj->as.instance.fields[i] = val_retain(newval);
                return;
            }
        }
        vm_error(vm, line, "struct '%s' has no field '%s'",
                 obj->as.instance.type_name, attr);
        return;
    }
    vm_error(vm, line, "type %s is not assignable", val_type_name(obj->type));
}

/* =========================================================================
 * dispatch_spectonfield_method_vm — D.7 SpectonField method dispatcher (VM path)
 * ====================================================================== */

#define SFV_ARG_INT(i) \
    (args[i]->type == VAL_INT   ? (int)args[i]->as.integer   \
   : args[i]->type == VAL_FLOAT ? (int)args[i]->as.number    \
   : args[i]->type == VAL_SPECT ? (int)spect_collapse(args[i]->as.spect) \
   : 0)

static Value* dispatch_spectonfield_method_vm(VM* vm, Value* obj,
                                               const char* method,
                                               Value** args, int argc, int line) {
    Value* vw_val = val_map_get(obj, "__w__");
    Value* vh_val = val_map_get(obj, "__h__");
    Value* cells  = val_map_get(obj, "__cells__");

    int w = (vw_val && vw_val->type == VAL_INT) ? (int)vw_val->as.integer : 1;
    int h = (vh_val && vh_val->type == VAL_INT) ? (int)vh_val->as.integer : 1;

    if (!cells || cells->type != VAL_LIST) {
        Value* nc = val_list_new();
        val_map_set(obj, "__cells__", nc);
        val_release(nc);
        cells = val_map_get(obj, "__cells__");
    }
    SpectList* lst = cells->as.list;

    if (strcmp(method, "width") == 0)  return val_int((int64_t)w);
    if (strcmp(method, "height") == 0) return val_int((int64_t)h);
    if (strcmp(method, "size") == 0)   return val_int((int64_t)(w * h));

    if (strcmp(method, "get") == 0) {
        int idx = -1;
        if (argc == 1) {
            idx = SFV_ARG_INT(0);
        } else if (argc >= 2) {
            int x = SFV_ARG_INT(0);
            int y = SFV_ARG_INT(1);
            idx = y * w + x;
        }
        if (idx < 0 || idx >= lst->length) {
            vm_error(vm, line, "SpectonField.get: index %d out of bounds (size %d)", idx, lst->length);
            return val_null();
        }
        Value* cell = lst->items[idx];
        return cell ? val_retain(cell) : val_null();
    }

    if (strcmp(method, "set") == 0) {
        int idx = -1;
        Value* new_val = NULL;
        if (argc == 2) {
            idx = SFV_ARG_INT(0);
            new_val = args[1];
        } else if (argc >= 3) {
            int x = SFV_ARG_INT(0);
            int y = SFV_ARG_INT(1);
            idx = y * w + x;
            new_val = args[2];
        } else {
            vm_error(vm, line, "SpectonField.set: wrong number of args");
            return val_null();
        }
        if (idx < 0 || idx >= lst->length) {
            vm_error(vm, line, "SpectonField.set: index %d out of bounds (size %d)", idx, lst->length);
            return val_null();
        }
        if (!new_val || new_val->type != VAL_SPECT) {
            vm_error(vm, line, "SpectonField.set: value must be a Specton");
            return val_null();
        }
        val_release(lst->items[idx]);
        lst->items[idx] = val_retain(new_val);
        return val_null();
    }

    if (strcmp(method, "observe_all") == 0) {
        for (int i = 0; i < lst->length; i++) {
            Value* cell = lst->items[i];
            if (cell && cell->type == VAL_SPECT && cell->as.spect.mode == SPECT_WAVE) {
                uint8_t observed = spect_observe(cell->as.spect);
                Value* fc = val_spect(spect_fixed(observed));
                val_release(lst->items[i]);
                lst->items[i] = fc;
            }
        }
        return val_null();
    }

    if (strcmp(method, "map_inplace") == 0) {
        if (argc < 1 || (args[0]->type != VAL_NATIVE && args[0]->type != VAL_FUNC)) {
            vm_error(vm, line, "SpectonField.map_inplace: argument must be a function");
            return val_null();
        }
        Value* fn = args[0];
        for (int i = 0; i < lst->length; i++) {
            Value* cell = lst->items[i];
            Value* result_cell = NULL;
            if (fn->type == VAL_NATIVE) {
                result_cell = fn->as.native(NULL, &cell, 1);
            } else {
                result_cell = vm_call_func(vm, fn, &cell, 1, line);
            }
            if (!result_cell || vm->had_error) return val_null();
            if (result_cell->type != VAL_SPECT) { val_release(result_cell); continue; }
            val_release(lst->items[i]);
            lst->items[i] = result_cell;
        }
        return val_null();
    }

    if (strcmp(method, "entropy_sum") == 0) {
        double sum = 0.0;
        for (int i = 0; i < lst->length; i++) {
            Value* cell = lst->items[i];
            if (cell && cell->type == VAL_SPECT)
                sum += (double)spect_entropy(cell->as.spect);
        }
        return val_float(sum);
    }

    if (strcmp(method, "peak_list") == 0) {
        Value* result = val_list_new();
        for (int i = 0; i < lst->length; i++) {
            Value* cell = lst->items[i];
            Value* pk = (cell && cell->type == VAL_SPECT)
                        ? val_int((int64_t)spect_peak(cell->as.spect))
                        : val_int(0);
            val_list_append(result, pk);
            val_release(pk);
        }
        return result;
    }

    if (strcmp(method, "serialize") == 0) {
        size_t cap = 64 + (size_t)lst->length * 160;
        char* buf = (char*)malloc(cap);
        if (!buf) return val_str("{}");
        int pos = 0;
        pos += snprintf(buf + pos, cap - (size_t)pos,
                        "{\"w\":%d,\"h\":%d,\"cells\":[", w, h);
        for (int i = 0; i < lst->length; i++) {
            Value* cell = lst->items[i];
            if (i > 0 && pos < (int)cap - 1) buf[pos++] = ',';
            if (!cell || cell->type != VAL_SPECT) {
                pos += snprintf(buf + pos, cap - (size_t)pos, "{\"mode\":\"fixed\",\"val\":0}");
                continue;
            }
            Specton sp = cell->as.spect;
            if (sp.mode == SPECT_FIXED) {
                pos += snprintf(buf + pos, cap - (size_t)pos,
                                "{\"mode\":\"fixed\",\"val\":%d}", (int)sp.data.fixed_val);
            } else if (sp.mode == SPECT_RANGE) {
                pos += snprintf(buf + pos, cap - (size_t)pos,
                                "{\"mode\":\"range\",\"lo\":%d,\"hi\":%d}",
                                (int)sp.data.range.lo, (int)sp.data.range.hi);
            } else {
                pos += snprintf(buf + pos, cap - (size_t)pos, "{\"mode\":\"wave\",\"weights\":[");
                for (int wi = 0; wi < SPECT_STATES; wi++) {
                    if (wi > 0 && pos < (int)cap - 1) buf[pos++] = ',';
                    pos += snprintf(buf + pos, cap - (size_t)pos, "%.6f", (double)sp.data.wave[wi]);
                }
                pos += snprintf(buf + pos, cap - (size_t)pos, "]}");
            }
        }
        if (pos < (int)cap - 1) buf[pos++] = ']';
        if (pos < (int)cap - 1) buf[pos++] = '}';
        if (pos < (int)cap)     buf[pos]   = '\0';
        else buf[cap - 1] = '\0';
        return val_str_own(buf);
    }

    if (strcmp(method, "replicate") == 0) {
        const char* agent_id = "unknown";
        if (argc >= 1 && args[0]->type == VAL_STR && args[0]->as.string)
            agent_id = args[0]->as.string;
        printf("[SpectonField] replicating to %s (stub)\n", agent_id);
        return val_retain(obj);
    }

    if (strcmp(method, "broadcast") == 0) {
        printf("[SpectonField] broadcasting to all agents (stub)\n");
        return val_retain(obj);
    }

    vm_error(vm, line, "SpectonField has no method '%s'", method);
    return val_null();
}
#undef SFV_ARG_INT

/* =========================================================================
 * dispatch_spectondb_method_vm — D.12 SpectonDB method dispatcher (VM path)
 * ====================================================================== */

static Value* dispatch_spectondb_method_vm(VM* vm, Value* obj,
                                            const char* method,
                                            Value** args, int argc, int line) {
    Value* store = val_map_get(obj, "__store__");
    if (!store || store->type != VAL_MAP) {
        Value* new_store = val_map_new();
        val_map_set(obj, "__store__", new_store);
        val_release(new_store);
        store = val_map_get(obj, "__store__");
    }

    if (strcmp(method, "set") == 0) {
        if (argc < 2) { vm_error(vm, line, "SpectonDB.set(key, specton) needs 2 args"); return val_null(); }
        if (args[0]->type != VAL_STR) { vm_error(vm, line, "SpectonDB.set: key must be a string"); return val_null(); }
        if (args[1]->type != VAL_SPECT) { vm_error(vm, line, "SpectonDB.set: value must be a Specton"); return val_null(); }
        val_map_set(store, args[0]->as.string, args[1]);
        return val_null();
    }

    if (strcmp(method, "get") == 0) {
        if (argc < 1) return val_null();
        if (args[0]->type != VAL_STR) return val_null();
        Value* v = val_map_get(store, args[0]->as.string);
        return v ? val_retain(v) : val_null();
    }

    if (strcmp(method, "sample") == 0) {
        if (argc < 1) return val_null();
        if (args[0]->type != VAL_STR) return val_null();
        Value* v = val_map_get(store, args[0]->as.string);
        if (!v || v->type != VAL_SPECT) return val_null();
        uint8_t observed = spect_observe(v->as.spect);
        return val_spect(spect_fixed(observed));
    }

    if (strcmp(method, "update") == 0) {
        if (argc < 2) { vm_error(vm, line, "SpectonDB.update(key, evidence) needs 2 args"); return val_null(); }
        if (args[0]->type != VAL_STR) { vm_error(vm, line, "SpectonDB.update: key must be a string"); return val_null(); }
        if (args[1]->type != VAL_SPECT) { vm_error(vm, line, "SpectonDB.update: evidence must be a Specton"); return val_null(); }
        Value* existing = val_map_get(store, args[0]->as.string);
        if (!existing || existing->type != VAL_SPECT) {
            val_map_set(store, args[0]->as.string, args[1]);
            return val_null();
        }
        Specton prior    = spect_to_wave(existing->as.spect);
        Specton evidence = spect_to_wave(args[1]->as.spect);
        float fused[SPECT_STATES];
        float sum = 0.0f;
        for (int i = 0; i < SPECT_STATES; i++) {
            fused[i] = spect_weight_at(prior, (uint8_t)i)
                     * spect_weight_at(evidence, (uint8_t)i);
            sum += fused[i];
        }
        if (sum <= 0.0f) {
            for (int i = 0; i < SPECT_STATES; i++) fused[i] = 0.1f;
        } else {
            for (int i = 0; i < SPECT_STATES; i++) fused[i] /= sum;
        }
        Value* updated = val_spect(spect_wave(fused));
        val_map_set(store, args[0]->as.string, updated);
        val_release(updated);
        return val_null();
    }

    if (strcmp(method, "has") == 0) {
        if (argc < 1) return val_bool(0);
        if (args[0]->type != VAL_STR) return val_bool(0);
        return val_bool(val_map_has(store, args[0]->as.string));
    }

    if (strcmp(method, "delete") == 0) {
        if (argc < 1) return val_null();
        if (args[0]->type != VAL_STR) return val_null();
        val_map_delete(store, args[0]->as.string);
        return val_null();
    }

    if (strcmp(method, "keys") == 0)
        return val_map_keys(store);

    if (strcmp(method, "len") == 0)
        return val_int((int64_t)val_map_len(store));

    if (strcmp(method, "clear") == 0) {
        Value* new_store = val_map_new();
        val_map_set(obj, "__store__", new_store);
        val_release(new_store);
        return val_null();
    }

    vm_error(vm, line, "SpectonDB has no method '%s'", method);
    return val_null();
}

/* =========================================================================
 * OP_CALL_METHOD — dispatch method call on a value
 * ====================================================================== */

static Value* vm_call_method(VM* vm, Value* obj, const char* method,
                             Value** args, int argc, int line) {
    /* --- Specton methods --- */
    if (obj->type == VAL_SPECT) {
        Specton s = obj->as.spect;
        if (strcmp(method, "collapse") == 0)
            return val_int((int64_t)spect_collapse(s));
        if (strcmp(method, "peak") == 0)
            return val_int((int64_t)spect_peak(s));
        if (strcmp(method, "entropy") == 0)
            return val_float((double)spect_entropy(s));
        if (strcmp(method, "to_wave") == 0)
            return val_spect(spect_to_wave(s));
        if (strcmp(method, "invert") == 0)
            return val_spect(spect_invert(s));
        if (strcmp(method, "print_wave") == 0) {
            spect_print_wave(s);
            return val_null();
        }
        if (strcmp(method, "println") == 0) {
            spect_println(s);
            return val_null();
        }
        if (strcmp(method, "resonate") == 0 && argc >= 1 && args[0]->type == VAL_SPECT)
            return val_spect(spect_resonate(s, args[0]->as.spect));
        if (strcmp(method, "spread") == 0 && argc >= 1 && args[0]->type == VAL_SPECT)
            return val_spect(spect_spread(s, args[0]->as.spect));
        if (strcmp(method, "interfere") == 0 && argc >= 1 && args[0]->type == VAL_SPECT)
            return val_spect(spect_interfere(s, args[0]->as.spect));
        /* ---- mode query ---- */
        if (strcmp(method, "is_fixed") == 0)
            return val_bool(spect_is_fixed(s));
        if (strcmp(method, "is_wave") == 0)
            return val_bool(spect_is_wave(s));
        if (strcmp(method, "is_range") == 0)
            return val_bool(spect_is_range(s));
        /* ---- wave weight access ---- */
        if (strcmp(method, "weight_at") == 0) {
            if (argc < 1) { vm_error(vm, line, "weight_at() needs 1 arg"); return val_null(); }
            int64_t idx_i = (args[0]->type == VAL_INT)   ? args[0]->as.integer
                          : (args[0]->type == VAL_FLOAT)  ? (int64_t)args[0]->as.number : 0;
            if (idx_i < 0 || idx_i >= SPECT_STATES) return val_float(0.0);
            return val_float((double)spect_weight_at(s, (uint8_t)idx_i));
        }
        /* ---- range bounds ---- */
        if (strcmp(method, "range_lo") == 0) {
            if (!spect_is_range(s)) return val_int((int64_t)spect_collapse(s));
            return val_int((int64_t)s.data.range.lo);
        }
        if (strcmp(method, "range_hi") == 0) {
            if (!spect_is_range(s)) return val_int((int64_t)spect_collapse(s));
            return val_int((int64_t)s.data.range.hi);
        }
        /* ---- probabilistic observation ---- */
        if (strcmp(method, "observe") == 0)
            return val_int((int64_t)spect_observe(s));
        /* ---- fixed_val alias ---- */
        if (strcmp(method, "fixed_val") == 0)
            return val_int((int64_t)spect_collapse(s));
        /* ---- mode conversion ---- */
        if (strcmp(method, "to_fixed") == 0)
            return val_spect(spect_to_fixed(s));
        if (strcmp(method, "to_range") == 0)
            return val_spect(spect_to_range(s));
        if (strcmp(method, "normalize") == 0)
            return val_spect(spect_normalize(s));
        if (strcmp(method, "amplify") == 0) {
            float factor = (argc >= 1 && args[0]->type == VAL_FLOAT) ? (float)args[0]->as.number
                         : (argc >= 1 && args[0]->type == VAL_INT)   ? (float)args[0]->as.integer : 1.0f;
            return val_spect(spect_amplify(s, factor));
        }
        if (strcmp(method, "attenuate") == 0) {
            float factor = (argc >= 1 && args[0]->type == VAL_FLOAT) ? (float)args[0]->as.number
                         : (argc >= 1 && args[0]->type == VAL_INT)   ? (float)args[0]->as.integer : 1.0f;
            return val_spect(spect_attenuate(s, factor));
        }
        if (strcmp(method, "is_certain") == 0)
            return val_bool(spect_is_certain(s));
        if (strcmp(method, "mode") == 0) {
            if (spect_is_fixed(s))  return val_str("fixed");
            if (spect_is_range(s))  return val_str("range");
            return val_str("wave");
        }
        if (strcmp(method, "collapse") == 0)
            return val_int((int64_t)spect_collapse(s));
        if (strcmp(method, "sample") == 0)
            return val_int((int64_t)spect_observe(s));
        if (strcmp(method, "to_wave") == 0)
            return val_spect(spect_to_wave(s));
        if (strcmp(method, "spread") == 0) {
            if (argc < 1 || args[0]->type != VAL_SPECT) { vm_error(vm, line, "spread() needs Specton arg"); return val_null(); }
            return val_spect(spect_spread(s, args[0]->as.spect));
        }
        if (strcmp(method, "interfere") == 0) {
            if (argc < 1 || args[0]->type != VAL_SPECT) { vm_error(vm, line, "interfere() needs Specton arg"); return val_null(); }
            return val_spect(spect_interfere(s, args[0]->as.spect));
        }
        if (strcmp(method, "resonate") == 0) {
            if (argc < 1 || args[0]->type != VAL_SPECT) { vm_error(vm, line, "resonate() needs Specton arg"); return val_null(); }
            return val_spect(spect_resonate(s, args[0]->as.spect));
        }
        if (strcmp(method, "invert") == 0)
            return val_spect(spect_invert(s));
        if (strcmp(method, "fuzz") == 0) {
            float radius = (argc >= 1) ? (float)((args[0]->type == VAL_FLOAT) ? args[0]->as.number
                                                 : (double)args[0]->as.integer) : 1.0f;
            uint8_t center = spect_collapse(s);
            float weights[10] = {0};
            float sum = 0.0f;
            for (int i = 0; i < 10; i++) {
                float dist = (float)(i > center ? i - center : center - i);
                float r2 = radius > 0.01f ? radius : 0.01f;
                weights[i] = expf(-0.5f * (dist/r2) * (dist/r2));
                sum += weights[i];
            }
            if (sum > 0.0f) for (int i = 0; i < 10; i++) weights[i] /= sum;
            return val_spect(spect_wave(weights));
        }
        if (strcmp(method, "superpose") == 0) {
            if (argc < 1 || args[0]->type != VAL_SPECT) { vm_error(vm, line, "superpose() needs Specton arg"); return val_null(); }
            Specton a = spect_to_wave(s);
            Specton b = spect_to_wave(args[0]->as.spect);
            float weights[10];
            float sum = 0.0f;
            for (int i = 0; i < 10; i++) {
                weights[i] = 0.5f * spect_weight_at(a, (uint8_t)i)
                           + 0.5f * spect_weight_at(b, (uint8_t)i);
                sum += weights[i];
            }
            if (sum > 0.0f) for (int i = 0; i < 10; i++) weights[i] /= sum;
            return val_spect(spect_wave(weights));
        }
        if (strcmp(method, "clamp") == 0) {
            if (argc < 2) { vm_error(vm, line, "clamp() needs lo, hi args"); return val_null(); }
            int lo = (int)((args[0]->type == VAL_INT) ? args[0]->as.integer : (int64_t)args[0]->as.number);
            int hi = (int)((args[1]->type == VAL_INT) ? args[1]->as.integer : (int64_t)args[1]->as.number);
            Specton ws = spect_to_wave(s);
            float weights[10];
            for (int i = 0; i < 10; i++)
                weights[i] = (i >= lo && i <= hi) ? spect_weight_at(ws, (uint8_t)i) : 0.0f;
            return val_spect(spect_wave_normalized(weights));
        }
        if (strcmp(method, "print") == 0) { spect_print(s); return val_null(); }
        if (strcmp(method, "println") == 0) { spect_println(s); return val_null(); }
        if (strcmp(method, "print_wave") == 0) { spect_print_wave(s); return val_null(); }
        if (strcmp(method, "states") == 0) return val_spect(s);
        vm_error(vm, line, "Specton has no method '%s'", method);
        return val_null();
    }

    /* --- SpectArray methods --- */
    if (obj->type == VAL_ARRAY) {
        SpectArray* arr = obj->as.array;
        if (strcmp(method, "len") == 0 || strcmp(method, "length") == 0 ||
            strcmp(method, "shape") == 0)
            return val_int((int64_t)arr->length);
        if (strcmp(method, "get") == 0) {
            if (argc < 1) { vm_error(vm, line, "get() needs 1 arg"); return val_null(); }
            int64_t idx_i = (args[0]->type == VAL_INT) ? args[0]->as.integer : (int64_t)args[0]->as.number;
            return val_spect(sarray_get(arr, (size_t)idx_i));
        }
        if (strcmp(method, "set") == 0) {
            if (argc < 2) { vm_error(vm, line, "set() needs 2 args"); return val_null(); }
            if (args[1]->type != VAL_SPECT) { vm_error(vm, line, "set() value must be Specton"); return val_null(); }
            int64_t idx_i = (args[0]->type == VAL_INT) ? args[0]->as.integer : (int64_t)args[0]->as.number;
            sarray_set(arr, (size_t)idx_i, args[1]->as.spect);
            return val_null();
        }
        if (strcmp(method, "dot") == 0) {
            if (argc < 1 || args[0]->type != VAL_ARRAY) {
                vm_error(vm, line, "dot() needs a SpectArray arg"); return val_null();
            }
            return val_spect(sarray_dot(arr, args[0]->as.array));
        }
        if (strcmp(method, "add") == 0) {
            if (argc < 1 || args[0]->type != VAL_ARRAY) {
                vm_error(vm, line, "add() needs a SpectArray arg"); return val_null();
            }
            SpectArray* r = sarray_add(arr, args[0]->as.array);
            return r ? val_array(r) : val_null();
        }
        if (strcmp(method, "mul") == 0) {
            if (argc < 1 || args[0]->type != VAL_ARRAY) {
                vm_error(vm, line, "mul() needs a SpectArray arg"); return val_null();
            }
            SpectArray* r = sarray_mul(arr, args[0]->as.array);
            return r ? val_array(r) : val_null();
        }
        if (strcmp(method, "collapse_all") == 0) {
            SpectArray* r = sarray_collapse_all(arr);
            return r ? val_array(r) : val_null();
        }
        if (strcmp(method, "entropy_map") == 0) {
            SpectArray* r = sarray_entropy_map(arr);
            return r ? val_array(r) : val_null();
        }
        if (strcmp(method, "mean_entropy") == 0 || strcmp(method, "entropy") == 0)
            return val_float((double)sarray_mean_entropy(arr));
        if (strcmp(method, "print") == 0) {
            sarray_print(arr);
            return val_null();
        }
        vm_error(vm, line, "Array has no method '%s'", method);
        return val_null();
    }

    /* --- String methods --- */
    if (obj->type == VAL_STR) {
        const char* s  = obj->as.string ? obj->as.string : "";
        size_t       slen = strlen(s);

        if (strcmp(method, "len") == 0 || strcmp(method, "length") == 0)
            return val_int((int64_t)utf8_len(s));

        if (strcmp(method, "upper") == 0) {
            int cap = (int)(slen * 4 + 1);
            char* r = (char*)malloc((size_t)cap);
            if (!r) return val_null();
            utf8_to_upper(s, r, cap);
            return val_str_own(r);
        }
        if (strcmp(method, "lower") == 0) {
            int cap = (int)(slen * 4 + 1);
            char* r = (char*)malloc((size_t)cap);
            if (!r) return val_null();
            utf8_to_lower(s, r, cap);
            return val_str_own(r);
        }
        if (strcmp(method, "chars") == 0) {
            Value* lst = val_list_new();
            const char* p = s;
            while (*p) {
                char chbuf[5];
                const char* prev = p;
                uint32_t cp = utf8_decode(&p);
                (void)cp;
                int blen = (int)(p - prev);
                memcpy(chbuf, prev, (size_t)blen);
                chbuf[blen] = '\0';
                Value* cv = val_str(chbuf);
                val_list_append(lst, cv);
                val_release(cv);
            }
            return lst;
        }
        if (strcmp(method, "strip") == 0) {
            const char* start = s;
            while (*start == ' ' || *start == '\t' || *start == '\n' || *start == '\r') start++;
            const char* end = s + slen;
            while (end > start && (*(end-1) == ' ' || *(end-1) == '\t' ||
                                   *(end-1) == '\n' || *(end-1) == '\r')) end--;
            size_t n = (size_t)(end - start);
            char* r = (char*)malloc(n + 1);
            if (!r) return val_null();
            memcpy(r, start, n); r[n] = '\0';
            return val_str_own(r);
        }
        if (strcmp(method, "contains") == 0) {
            if (argc < 1) return val_bool(0);
            char* sub = val_to_string(args[0]);
            int found = (strstr(s, sub) != NULL);
            free(sub);
            return val_bool(found);
        }
        if (strcmp(method, "find") == 0) {
            if (argc < 1) return val_int(-1);
            char* sub = val_to_string(args[0]);
            const char* p = strstr(s, sub);
            int64_t pos = p ? (int64_t)(p - s) : -1;
            free(sub);
            return val_int(pos);
        }
        if (strcmp(method, "startswith") == 0) {
            if (argc < 1) return val_bool(0);
            char* pre = val_to_string(args[0]);
            int yes = (strncmp(s, pre, strlen(pre)) == 0);
            free(pre);
            return val_bool(yes);
        }
        if (strcmp(method, "endswith") == 0) {
            if (argc < 1) return val_bool(0);
            char* suf = val_to_string(args[0]);
            size_t suflen = strlen(suf);
            int yes = (slen >= suflen && strcmp(s + slen - suflen, suf) == 0);
            free(suf);
            return val_bool(yes);
        }
        if (strcmp(method, "replace") == 0) {
            if (argc < 2) return val_retain(obj);
            char* old_s = val_to_string(args[0]);
            char* new_s = val_to_string(args[1]);
            size_t olen = strlen(old_s), nlen = strlen(new_s);
            if (olen == 0) {  /* empty needle: strstr(p,"") loops forever — no-op */
                free(old_s); free(new_s);
                return val_retain(obj);
            }
            int cnt = 0; const char* p = s;
            while ((p = strstr(p, old_s))) { cnt++; p += olen; }
            size_t rsz = slen + (size_t)cnt * (nlen > olen ? nlen - olen : 0) + 1;
            char* r = (char*)malloc(rsz); r[0] = '\0';
            const char* cur = s;
            while ((p = strstr(cur, old_s))) {
                strncat(r, cur, (size_t)(p - cur));
                strcat(r, new_s);
                cur = p + olen;
            }
            strcat(r, cur);
            free(old_s); free(new_s);
            return val_str_own(r);
        }
        if (strcmp(method, "split") == 0) {
            char* sep = (argc >= 1) ? val_to_string(args[0]) : NULL;
            Value* lst = val_list_new();
            if (!sep || strlen(sep) == 0) {
                const char* p = s;
                while (*p) {
                    while (*p == ' ' || *p == '\t' || *p == '\n') p++;
                    if (!*p) break;
                    const char* start = p;
                    while (*p && *p != ' ' && *p != '\t' && *p != '\n') p++;
                    char* word = (char*)malloc((size_t)(p - start) + 1);
                    memcpy(word, start, (size_t)(p - start));
                    word[p - start] = '\0';
                    Value* ws = val_str_own(word);
                    val_list_append(lst, ws); val_release(ws);
                }
            } else {
                size_t seplen = strlen(sep);
                const char* cur2 = s;
                const char* p2;
                while ((p2 = strstr(cur2, sep))) {
                    char* piece = (char*)malloc((size_t)(p2 - cur2) + 1);
                    memcpy(piece, cur2, (size_t)(p2 - cur2));
                    piece[p2 - cur2] = '\0';
                    Value* ws2 = val_str_own(piece);
                    val_list_append(lst, ws2); val_release(ws2);
                    cur2 = p2 + seplen;
                }
                Value* tail = val_str(cur2);
                val_list_append(lst, tail); val_release(tail);
            }
            if (sep) free(sep);
            return lst;
        }
        if (strcmp(method, "sub") == 0 || strcmp(method, "slice") == 0) {
            /* s.sub(start)        — from start to end
             * s.sub(start, end)   — from start to (exclusive) end
             * Negative indices count from the end (python-style).        */
            int64_t a = (argc >= 1) ? ((args[0]->type == VAL_INT)
                                       ? args[0]->as.integer
                                       : (int64_t)args[0]->as.number) : 0;
            int64_t b = (argc >= 2) ? ((args[1]->type == VAL_INT)
                                       ? args[1]->as.integer
                                       : (int64_t)args[1]->as.number) : (int64_t)slen;
            if (a < 0) a += (int64_t)slen;
            if (b < 0) b += (int64_t)slen;
            if (a < 0) a = 0;
            if (b > (int64_t)slen) b = (int64_t)slen;
            if (a > b) a = b;
            size_t n = (size_t)(b - a);
            char* r = (char*)malloc(n + 1);
            if (!r) { vm_error(vm, line, "sub(): out of memory"); return val_null(); }
            memcpy(r, s + a, n); r[n] = '\0';
            return val_str_own(r);
        }
        if (strcmp(method, "join") == 0) {
            if (argc < 1 || args[0]->type != VAL_LIST) return val_str("");
            SpectList* jlst = args[0]->as.list;
            size_t total = 0;
            for (int i = 0; i < jlst->length; i++) {
                char* ps = val_to_string(jlst->items[i]);
                total += strlen(ps) + slen;
                free(ps);
            }
            char* r = (char*)malloc(total + 1); r[0] = '\0';
            for (int i = 0; i < jlst->length; i++) {
                if (i > 0) strcat(r, s);
                char* ps = val_to_string(jlst->items[i]);
                strcat(r, ps); free(ps);
            }
            return val_str_own(r);
        }
        vm_error(vm, line, "String has no method '%s'", method);
        return val_null();
    }

    /* --- List methods --- */
    if (obj->type == VAL_LIST) {
        SpectList* lst = obj->as.list;

        if (strcmp(method, "len") == 0 || strcmp(method, "length") == 0)
            return val_int((int64_t)lst->length);

        if (strcmp(method, "append") == 0) {
            if (argc < 1) { vm_error(vm, line, "append() needs 1 arg"); return val_null(); }
            val_list_append(obj, args[0]);
            return val_null();
        }
        if (strcmp(method, "pop") == 0) {
            Value* v;
            if (argc >= 1) {
                int64_t i = (args[0]->type == VAL_INT) ? args[0]->as.integer
                          : (int64_t)args[0]->as.number;
                v = val_list_pop_at(obj, (int)i);
            } else {
                v = val_list_pop(obj);
            }
            return v ? v : val_null();
        }
        if (strcmp(method, "insert") == 0) {
            if (argc < 2) { vm_error(vm, line, "insert() needs 2 args"); return val_null(); }
            int64_t idx_i = (args[0]->type == VAL_INT) ? args[0]->as.integer :
                            (args[0]->type == VAL_FLOAT) ? (int64_t)args[0]->as.number : 0;
            val_list_insert(obj, (int)idx_i, args[1]);
            return val_null();
        }
        if (strcmp(method, "remove") == 0) {
            if (argc < 1) { vm_error(vm, line, "remove() needs 1 arg"); return val_null(); }
            int found = -1;
            for (int i = 0; i < lst->length; i++) {
                if (val_equal(lst->items[i], args[0])) { found = i; break; }
            }
            if (found >= 0) {
                Value* popped = val_list_pop_at(obj, found);
                if (popped) val_release(popped);
            }
            return val_null();
        }
        if (strcmp(method, "get") == 0) {
            if (argc < 1) return val_null();
            int64_t idx_i = (args[0]->type == VAL_INT) ? args[0]->as.integer :
                            (args[0]->type == VAL_FLOAT) ? (int64_t)args[0]->as.number : 0;
            Value* v = val_list_get(obj, (int)idx_i);
            return v ? val_retain(v) : val_null();
        }
        if (strcmp(method, "set") == 0) {
            if (argc < 2) { vm_error(vm, line, "set() needs 2 args"); return val_null(); }
            int64_t idx_i = (args[0]->type == VAL_INT) ? args[0]->as.integer :
                            (args[0]->type == VAL_FLOAT) ? (int64_t)args[0]->as.number : 0;
            val_list_set(obj, (int)idx_i, args[1]);
            return val_null();
        }
        if (strcmp(method, "contains") == 0) {
            if (argc < 1) return val_bool(0);
            return val_bool(val_list_contains(obj, args[0]));
        }
        if (strcmp(method, "reverse") == 0) {
            val_list_reverse(obj);
            return val_null();
        }
        if (strcmp(method, "extend") == 0) {
            if (argc < 1 || args[0]->type != VAL_LIST) {
                vm_error(vm, line, "extend() needs a list arg"); return val_null();
            }
            val_list_extend(obj, args[0]);
            return val_null();
        }
        if (strcmp(method, "sort") == 0) {
            /* In-place insertion sort (ascending) */
            for (int i = 1; i < lst->length; i++) {
                Value* key = lst->items[i];
                int j = i - 1;
                while (j >= 0) {
                    Value* a = lst->items[j];
                    int gt = 0;
                    if ((a->type == VAL_INT || a->type == VAL_FLOAT) &&
                        (key->type == VAL_INT || key->type == VAL_FLOAT)) {
                        double av2 = (a->type == VAL_FLOAT) ? a->as.number : (double)a->as.integer;
                        double kv2 = (key->type == VAL_FLOAT) ? key->as.number : (double)key->as.integer;
                        gt = (av2 > kv2);
                    } else {
                        char* sa = val_to_string(a);
                        char* sk = val_to_string(key);
                        gt = (strcmp(sa, sk) > 0);
                        free(sa); free(sk);
                    }
                    if (!gt) break;
                    lst->items[j + 1] = lst->items[j];
                    j--;
                }
                lst->items[j + 1] = key;
            }
            return val_null();
        }
        if (strcmp(method, "join") == 0) {
            /* list.join(sep) → string */
            const char* sep2 = (argc >= 1 && args[0]->type == VAL_STR)
                               ? (args[0]->as.string ? args[0]->as.string : "") : "";
            size_t seplen2 = strlen(sep2);
            size_t total2 = 0;
            for (int i = 0; i < lst->length; i++) {
                char* ps = val_to_string(lst->items[i]);
                total2 += strlen(ps) + seplen2;
                free(ps);
            }
            char* r2 = (char*)malloc(total2 + 1); r2[0] = '\0';
            for (int i = 0; i < lst->length; i++) {
                if (i > 0) strcat(r2, sep2);
                char* ps = val_to_string(lst->items[i]);
                strcat(r2, ps); free(ps);
            }
            return val_str_own(r2);
        }
        if (strcmp(method, "slice") == 0) {
            /* list.slice(start)        — sublist from start to end
             * list.slice(start, stop)  — sublist from start to stop (exclusive) */
            int slen2 = lst->length;
            int start2 = 0, stop2 = slen2;
            if (argc >= 1) {
                start2 = (int)((args[0]->type == VAL_INT) ? args[0]->as.integer
                                                          : (int64_t)args[0]->as.number);
                if (start2 < 0) start2 = slen2 + start2;
                if (start2 < 0) start2 = 0;
                if (start2 > slen2) start2 = slen2;
            }
            if (argc >= 2) {
                stop2 = (int)((args[1]->type == VAL_INT) ? args[1]->as.integer
                                                         : (int64_t)args[1]->as.number);
                if (stop2 < 0) stop2 = slen2 + stop2;
                if (stop2 < 0) stop2 = 0;
                if (stop2 > slen2) stop2 = slen2;
            }
            Value* sliced = val_list_new();
            for (int i = start2; i < stop2; i++)
                val_list_append(sliced, lst->items[i]);
            return sliced;
        }
        vm_error(vm, line, "list has no method '%s'", method);
        return val_null();
    }

    /* --- Map methods ---
     *
     * Order matters: namespace dispatch FIRST.  If the method name exists
     * as a callable value in the map (e.g. os.remove, math.sin), call it.
     * Only fall through to built-in generic map methods (.get / .set /
     * .has / .delete / .keys / .values / .len) when the key isn't bound to
     * a function.  Otherwise os.remove("file") would be hijacked by the
     * generic map.remove() method and remove the key "file" instead of
     * deleting the actual file.                                          */
    if (obj->type == VAL_MAP) {
        /* StringBuilder dispatch */
        {
            Value* type_v = val_map_get(obj, "__type__");
            if (type_v && type_v->type == VAL_STR &&
                strcmp(type_v->as.string, "StringBuilder") == 0) {
                Value* parts = val_map_get(obj, "__parts__");
                if (!parts || parts->type != VAL_LIST) {
                    Value* new_parts = val_list_new();
                    val_map_set(obj, "__parts__", new_parts);
                    val_release(new_parts);
                    parts = val_map_get(obj, "__parts__");
                }
                if (strcmp(method, "append") == 0) {
                    if (argc < 1) return val_null();
                    char* s = val_to_string(args[0]);
                    val_list_append_own(parts, val_str(s));
                    free(s);
                    return val_null();
                } else if (strcmp(method, "append_line") == 0) {
                    if (argc < 1) {
                        val_list_append_own(parts, val_str("\n"));
                    } else {
                        char* s = val_to_string(args[0]);
                        size_t sblen = strlen(s);
                        char* nl = (char*)malloc(sblen + 2);
                        memcpy(nl, s, sblen);
                        nl[sblen] = '\n'; nl[sblen + 1] = '\0';
                        free(s);
                        val_list_append(parts, val_str_own(nl));
                    }
                    return val_null();
                } else if (strcmp(method, "build") == 0) {
                    SpectList* plst = parts->as.list;
                    size_t total = 0;
                    for (int i = 0; i < plst->length; i++) {
                        Value* p = plst->items[i];
                        if (p && p->type == VAL_STR && p->as.string)
                            total += strlen(p->as.string);
                    }
                    char* buf = (char*)malloc(total + 1);
                    buf[0] = '\0';
                    for (int i = 0; i < plst->length; i++) {
                        Value* p = plst->items[i];
                        if (p && p->type == VAL_STR && p->as.string)
                            strcat(buf, p->as.string);
                    }
                    return val_str_own(buf);
                } else if (strcmp(method, "clear") == 0) {
                    Value* new_parts = val_list_new();
                    val_map_set(obj, "__parts__", new_parts);
                    val_release(new_parts);
                    return val_null();
                } else if (strcmp(method, "len") == 0) {
                    SpectList* plst = parts->as.list;
                    size_t total = 0;
                    for (int i = 0; i < plst->length; i++) {
                        Value* p = plst->items[i];
                        if (p && p->type == VAL_STR && p->as.string)
                            total += strlen(p->as.string);
                    }
                    return val_int((int64_t)total);
                } else {
                    vm_error(vm, line, "StringBuilder has no method '%s'", method);
                    return val_null();
                }
            }
        }
        /* FedStub dispatch — stub for federated ask() in VM mode */
        {
            Value* type_v = val_map_get(obj, "__type__");
            if (type_v && type_v->type == VAL_STR &&
                strcmp(type_v->as.string, "FedStub") == 0) {
                if (strcmp(method, "request_id") == 0) {
                    Value* rid = val_map_get(obj, "__req_id__");
                    return rid ? val_retain(rid) : val_str("fed-stub-0000");
                }
                if (strcmp(method, "collapse") == 0) {
                    /* Return a stub answer string so string concatenation works */
                    return val_str("[stubbed answer]");
                }
                if (strcmp(method, "entropy") == 0) {
                    return val_float(0.0);
                }
                vm_error(vm, line, "FedStub has no method '%s'", method);
                return val_null();
            }
        }
        /* SpectonField dispatch (D.7) */
        {
            Value* type_v = val_map_get(obj, "__type__");
            if (type_v && type_v->type == VAL_STR &&
                strcmp(type_v->as.string, "SpectonField") == 0) {
                return dispatch_spectonfield_method_vm(vm, obj, method, args, argc, line);
            }
        }
        /* SpectonDB dispatch (D.12) */
        {
            Value* type_v = val_map_get(obj, "__type__");
            if (type_v && type_v->type == VAL_STR &&
                strcmp(type_v->as.string, "SpectonDB") == 0) {
                return dispatch_spectondb_method_vm(vm, obj, method, args, argc, line);
            }
        }
        {
            Value* fn0 = val_map_get(obj, method);
            if (fn0 && (fn0->type == VAL_FUNC || fn0->type == VAL_NATIVE)) {
                val_retain(fn0);
                Value* res = vm_call_func(vm, fn0, args, argc, line);
                val_release(fn0);
                return res;
            }
        }
        if (strcmp(method, "get") == 0) {
            if (argc < 1) return val_null();
            char* k = val_to_string(args[0]);
            Value* v2 = val_map_get(obj, k);
            free(k);
            return v2 ? val_retain(v2) : val_null();
        }
        if (strcmp(method, "set") == 0) {
            if (argc < 2) { vm_error(vm, line, "map.set() needs 2 args"); return val_null(); }
            char* k = val_to_string(args[0]);
            val_map_set(obj, k, args[1]);
            free(k);
            return val_null();
        }
        if (strcmp(method, "has") == 0 || strcmp(method, "contains") == 0) {
            if (argc < 1) return val_bool(0);
            char* k = val_to_string(args[0]);
            int yes2 = val_map_has(obj, k);
            free(k);
            return val_bool(yes2);
        }
        if (strcmp(method, "delete") == 0 || strcmp(method, "remove") == 0) {
            if (argc < 1) return val_null();
            char* k = val_to_string(args[0]);
            val_map_delete(obj, k);
            free(k);
            return val_null();
        }
        if (strcmp(method, "keys") == 0)
            return val_map_keys(obj);
        if (strcmp(method, "values") == 0)
            return val_map_values(obj);
        if (strcmp(method, "len") == 0 || strcmp(method, "length") == 0)
            return val_int((int64_t)val_map_len(obj));
        /* Namespace / module map fallback: look up the method name as a key
         * and call the resulting value as a function.  This enables the
         * math.sin(x), random.randint(a,b), io.read(p) calling style.
         *
         * val_map_get returns a BORROWED ref — retain before calling so it
         * stays alive even if the called code mutates or releases the map.  */
        {
            Value* fn2 = val_map_get(obj, method);
            if (fn2 && (fn2->type == VAL_FUNC || fn2->type == VAL_NATIVE)) {
                val_retain(fn2);
                Value* res = vm_call_func(vm, fn2, args, argc, line);
                val_release(fn2);
                return res;
            }
            if (fn2 && fn2->type != VAL_NULL) {
                /* Key exists but isn't callable — return it as a property   */
                return val_retain(fn2);
            }
        }
        vm_error(vm, line, "map has no method '%s'", method);
        return val_null();
    }

    /* --- Struct instance methods --- */
    if (obj->type == VAL_STRUCT_INSTANCE) {
        Value* meth = env_get(obj->as.instance.methods, method);
        if (!meth) {
            vm_error(vm, line, "struct '%s' has no method '%s'",
                     obj->as.instance.type_name, method);
            return val_null();
        }
        /* Build argument list with 'self' prepended */
        int total = argc + 1;
        Value** full_args = (Value**)malloc((size_t)total * sizeof(Value*));
        if (!full_args) { vm_error(vm, line, "out of memory"); return val_null(); }
        full_args[0] = obj;
        for (int i = 0; i < argc; i++) full_args[i + 1] = args[i];
        Value* result = vm_call_func(vm, meth, full_args, total, line);
        free(full_args);
        return result ? result : val_null();
    }

    /* --- SpectMatrix methods --- */
    if (obj->type == VAL_MATRIX) {
        SpectMatrix* mat = obj->as.matrix;

        /* Tiny inline helper: coerce a Value* to int64_t */
        #define VM_VAL_TO_INT(v) \
            ((v)->type == VAL_INT   ? (v)->as.integer  : \
             (v)->type == VAL_FLOAT ? (int64_t)(v)->as.number : 0)

        if (strcmp(method, "rows") == 0)
            return val_int((int64_t)mat->rows);
        if (strcmp(method, "cols") == 0)
            return val_int((int64_t)mat->cols);
        if (strcmp(method, "shape") == 0) {
            Value* lst = val_list_new();
            Value* r = val_int((int64_t)mat->rows);
            Value* c = val_int((int64_t)mat->cols);
            val_list_append(lst, r); val_list_append(lst, c);
            val_release(r); val_release(c);
            return lst;
        }
        if (strcmp(method, "get") == 0) {
            if (argc < 2) { vm_error(vm, line, "matrix.get() needs 2 args"); return val_null(); }
            return val_spect(smat_get(mat,
                (size_t)VM_VAL_TO_INT(args[0]),
                (size_t)VM_VAL_TO_INT(args[1])));
        }
        if (strcmp(method, "set") == 0) {
            if (argc < 3) { vm_error(vm, line, "matrix.set() needs 3 args: row, col, specton"); return val_null(); }
            size_t r = (size_t)VM_VAL_TO_INT(args[0]);
            size_t c = (size_t)VM_VAL_TO_INT(args[1]);
            Specton sv = (args[2]->type == VAL_SPECT)
                       ? args[2]->as.spect
                       : spect_fixed((uint8_t)(VM_VAL_TO_INT(args[2]) & 9));
            smat_set(mat, r, c, sv);
            return val_null();
        }
        if (strcmp(method, "transpose") == 0) {
            SpectMatrix* t = smat_transpose(mat);
            if (!t) { vm_error(vm, line, "transpose: out of memory"); return val_null(); }
            return val_matrix(t);
        }
        if (strcmp(method, "matmul") == 0) {
            if (argc < 1 || args[0]->type != VAL_MATRIX) {
                vm_error(vm, line, "matmul() needs a SpectMatrix arg");
                return val_null();
            }
            SpectMatrix* m = smat_matmul(mat, args[0]->as.matrix);
            if (!m) { vm_error(vm, line, "matmul: dimension mismatch"); return val_null(); }
            return val_matrix(m);
        }
        if (strcmp(method, "add") == 0) {
            if (argc < 1 || args[0]->type != VAL_MATRIX) {
                vm_error(vm, line, "matrix.add() needs a SpectMatrix arg");
                return val_null();
            }
            SpectMatrix* r = smat_add(mat, args[0]->as.matrix);
            return r ? val_matrix(r) : val_null();
        }
        if (strcmp(method, "mul") == 0) {
            if (argc < 1 || args[0]->type != VAL_MATRIX) {
                vm_error(vm, line, "matrix.mul() needs a SpectMatrix arg");
                return val_null();
            }
            SpectMatrix* r = smat_mul(mat, args[0]->as.matrix);
            return r ? val_matrix(r) : val_null();
        }
        if (strcmp(method, "collapse_all") == 0) {
            SpectMatrix* cm = smat_collapse_all(mat);
            if (!cm) { vm_error(vm, line, "collapse_all: out of memory"); return val_null(); }
            return val_matrix(cm);
        }
        if (strcmp(method, "entropy_map") == 0) {
            SpectMatrix* em = smat_entropy_map(mat);
            if (!em) { vm_error(vm, line, "entropy_map: out of memory"); return val_null(); }
            return val_matrix(em);
        }
        if (strcmp(method, "row") == 0) {
            if (argc < 1) { vm_error(vm, line, "matrix.row() needs index"); return val_null(); }
            SpectArray* r = smat_row(mat, (size_t)VM_VAL_TO_INT(args[0]));
            return r ? val_array(r) : val_null();
        }
        if (strcmp(method, "col") == 0) {
            if (argc < 1) { vm_error(vm, line, "matrix.col() needs index"); return val_null(); }
            SpectArray* r = smat_col(mat, (size_t)VM_VAL_TO_INT(args[0]));
            return r ? val_array(r) : val_null();
        }
        if (strcmp(method, "print") == 0) {
            smat_print(mat);
            return val_null();
        }
        #undef VM_VAL_TO_INT

        vm_error(vm, line, "SpectMatrix has no method '%s'", method);
        return val_null();
    }

    vm_error(vm, line, "type %s has no method '%s'",
             val_type_name(obj->type), method);
    return val_null();
}

/* =========================================================================
 * vm_call_func — call a VAL_FUNC or VAL_NATIVE with given args
 *
 * Returns a new reference (ref_count >= 1).  Caller must val_release().
 * ====================================================================== */

static Value* vm_call_func(VM* vm, Value* fn, Value** args, int argc, int line) {
    if (!fn) { vm_error(vm, line, "attempt to call NULL"); return val_null(); }

    if (fn->type == VAL_NATIVE) {
        /* Capability check — refuse the call if its tagged capability isn't
         * in the VM's active set.  Untagged natives (math, len, tostr, ...)
         * are pure and always allowed.                                     */
        if (!cap_set_allows_native(&vm->caps, fn->as.native)) {
            const char* needed = cap_of(fn->as.native);
            vm_error(vm, line,
                "capability '%s' required but not granted "
                "[medic-pathology: capability_violation]",
                needed ? needed : "(unknown)");
            return val_null();
        }
        /* Native functions expect an Interpreter*.  We pass NULL since the
         * VM does not have one.  Most builtins only use it for error reporting;
         * they receive the args directly.
         * We create a minimal temporary Interpreter wrapper so builtins that
         * call interp_error don't crash. */

        /* Many builtins cast the first arg through ARG_* macros and don't
         * dereference interp at all — passing NULL is fine for those.
         * For safety we still pass NULL and accept that error-reporting inside
         * natives won't propagate back to the VM cleanly in this first
         * implementation. */
        Interpreter stub;
        memset(&stub, 0, sizeof(stub));
        stub.globals      = vm->globals;
        stub.current_env  = vm->current_env;
        stub.signal       = SIG_NONE;
        stub.sim_mode     = vm->sim_mode;

        Value* result = fn->as.native(&stub, args, argc);

        /* Release any heap modules_load may have appended to the stub's
         * retention lists (normally freed by interp_free).
         * C.7: Free the AST node elements first (the array only holds the
         * pointer array, not the individual AST nodes themselves).        */
        for (int _i = 0; _i < stub.retained_module_count; _i++) {
            if (stub.retained_module_asts[_i])
                node_free(stub.retained_module_asts[_i]);
        }
        free(stub.retained_module_asts);
        for (int _i = 0; _i < stub.retained_module_env_count; _i++) {
            if (stub.retained_module_envs[_i])
                env_release(stub.retained_module_envs[_i]);
        }
        free(stub.retained_module_envs);
        /* Release a return_val that a native may have set but that no one
         * else will ever claim.                                           */
        if (stub.return_val) val_release(stub.return_val);

        if (stub.signal == SIG_ERROR) {
            vm_error(vm, line, "%s", stub.error_msg);
        }
        return result ? result : val_null();
    }

    if (fn->type == VAL_FUNC) {
        /* Check if this is a struct constructor (body = ND_STRUCT_DEF) */
        ASTNode* body_node = fn->as.func.body;
        if (body_node && body_node->kind == ND_STRUCT_DEF) {
            /* Instantiate struct */
            ASTNode* sdef = body_node;
            int nfields = fn->as.func.param_count;
            char** fnames = (char**)calloc((size_t)(nfields > 0 ? nfields : 1), sizeof(char*));
            Value** fvals  = (Value**)calloc((size_t)(nfields > 0 ? nfields : 1), sizeof(Value*));
            if (!fnames || !fvals) {
                free(fnames); free(fvals);
                vm_error(vm, line, "out of memory creating struct instance");
                return val_null();
            }
            for (int i = 0; i < nfields; i++) {
                fnames[i] = strdup(fn->as.func.param_names[i]);
                if (i < argc) {
                    fvals[i] = val_retain(args[i]);
                } else {
                    /* check for default value in the field_def */
                    ASTNode* fdef_node = (i < sdef->as.struct_def.fields.count)
                                       ? sdef->as.struct_def.fields.items[i] : NULL;
                    if (fdef_node && fdef_node->as.field_def.default_val) {
                        /* Compile and execute the default field value expression.
                         * Wrap it in a synthetic ND_PROGRAM and use bc_compile. */
                        ASTNode* def_expr = fdef_node->as.field_def.default_val;
                        /* Build a synthetic expr-stmt wrapping the default value */
                        ASTNode expr_stmt_node;
                        memset(&expr_stmt_node, 0, sizeof(expr_stmt_node));
                        expr_stmt_node.kind = ND_EXPR_STMT;
                        expr_stmt_node.line = def_expr->line;
                        expr_stmt_node.as.expr_stmt.expr = def_expr;

                        /* Build a synthetic program with a single return statement */
                        ASTNode ret_node;
                        memset(&ret_node, 0, sizeof(ret_node));
                        ret_node.kind = ND_RETURN;
                        ret_node.line = def_expr->line;
                        ret_node.as.ret.value = def_expr;

                        ASTNode* prog_stmts[1] = { &ret_node };
                        ASTNode prog_node;
                        memset(&prog_node, 0, sizeof(prog_node));
                        prog_node.kind = ND_PROGRAM;
                        prog_node.as.program.stmts.items = prog_stmts;
                        prog_node.as.program.stmts.count = 1;
                        prog_node.as.program.stmts.cap   = 1;

                        Chunk tmp_chunk;
                        chunk_init(&tmp_chunk);
                        char tmp_err[256] = {0};
                        int ok2 = bc_compile(&prog_node, &tmp_chunk, tmp_err);
                        if (ok2) {
                            Env* def_env = env_new(vm->globals);
                            Value* def_ret = val_null();
                            vm_execute(vm, &tmp_chunk, def_env, &def_ret);
                            env_release(def_env);
                            chunk_free(&tmp_chunk);
                            if (vm->had_error) {
                                fvals[i] = val_null();
                                vm->had_error = 0; /* reset for field default error */
                            } else {
                                fvals[i] = def_ret;
                            }
                        } else {
                            chunk_free(&tmp_chunk);
                            fvals[i] = val_null();
                        }
                        (void)expr_stmt_node;
                    } else {
                        fvals[i] = val_null();
                    }
                }
            }
            /* Build method env from the struct_def's method list */
            Env* menv = env_new(NULL);
            NodeList* methods = &sdef->as.struct_def.methods;
            for (int i = 0; i < methods->count; i++) {
                ASTNode* mnode = methods->items[i];
                int npm = mnode->as.func_def.params.count;
                /* Prepend implicit 'self' if not already declared */
                int has_self = (npm > 0 &&
                    strcmp(mnode->as.func_def.params.items[0]->as.param.name, "self") == 0);
                int total_params = has_self ? npm : npm + 1;
                char** pnames = (char**)calloc((size_t)(total_params > 0 ? total_params : 1), sizeof(char*));
                if (!has_self) {
                    pnames[0] = strdup("self");
                    for (int j = 0; j < npm; j++)
                        pnames[j + 1] = strdup(mnode->as.func_def.params.items[j]->as.param.name);
                } else {
                    for (int j = 0; j < npm; j++)
                        pnames[j] = strdup(mnode->as.func_def.params.items[j]->as.param.name);
                }
                Value* mfn = val_func(mnode->as.func_def.name,
                                      pnames, total_params, mnode, vm->current_env, 1);
                for (int j = 0; j < total_params; j++) free(pnames[j]);
                free(pnames);
                env_define(menv, mnode->as.func_def.name, mfn);
                val_release(mfn);
            }
            Value* inst = (Value*)calloc(1, sizeof(Value));
            if (!inst) {
                env_release(menv);
                for (int i = 0; i < nfields; i++) { free(fnames[i]); val_release(fvals[i]); }
                free(fnames); free(fvals);
                vm_error(vm, line, "out of memory");
                return val_null();
            }
            inst->type      = VAL_STRUCT_INSTANCE;
            inst->ref_count = 1;
            snprintf(inst->as.instance.type_name, 64, "%.63s", sdef->as.struct_def.name);
            inst->as.instance.field_names  = fnames;
            inst->as.instance.fields       = fvals;
            inst->as.instance.field_count  = nfields;
            inst->as.instance.methods      = menv;
            return inst;
        }

        /* Regular function: body node is ND_FUNC_DEF — we compile its body */
        if (!body_node) {
            vm_error(vm, line, "function '%s' has no body", fn->as.func.name);
            return val_null();
        }

        /* Retrieve the body statements */
        NodeList* body_stmts = NULL;
        if (body_node->kind == ND_FUNC_DEF) {
            body_stmts = &body_node->as.func_def.body;
        } else {
            vm_error(vm, line, "unexpected function body node kind");
            return val_null();
        }

        /* ----------------------------------------------------------------
         * Decorator dispatch — @memoize, @profile, @parallel, @simd, @gpu, @quantum
         * ---------------------------------------------------------------- */
        int dec_has_memoize  = 0;
        int dec_has_profile  = 0;
        int dec_has_parallel = 0;
        int dec_has_simd     = 0;
        int dec_has_gpu      = 0;
        int dec_has_quantum  = 0;
        {
            ASTNode* fdef = body_node; /* kind == ND_FUNC_DEF */
            for (int di = 0; di < fdef->as.func_def.dec_count; di++) {
                const char* dn = fdef->as.func_def.decorators[di];
                if (strcmp(dn, "memoize")  == 0) dec_has_memoize  = 1;
                if (strcmp(dn, "profile")  == 0) dec_has_profile  = 1;
                if (strcmp(dn, "parallel") == 0) dec_has_parallel = 1;
                if (strcmp(dn, "simd")     == 0) dec_has_simd     = 1;
                if (strcmp(dn, "gpu")      == 0) dec_has_gpu      = 1;
                if (strcmp(dn, "quantum")  == 0) dec_has_quantum  = 1;
            }
        }
        /* Hint-only decorators */
        if (dec_has_simd)
            printf("[SIMD] '%s': vectorized ops active on SpectArrays\n",
                   fn->as.func.name);
        if (dec_has_gpu)
            printf("[GPU]  '%s': GPU dispatch unavailable in VM mode "
                   "(would compile to OpenCL kernel)\n", fn->as.func.name);
        if (dec_has_parallel)
            printf("[PARA] '%s': parallel hint noted — executing sequentially\n",
                   fn->as.func.name);

        /* @memoize — build cache key and check before compiling/executing */
        char   memo_cache_key[1024] = {0};
        char   memo_cache_var[96]   = {0};
        Value* memo_cache_map       = NULL;
        if (dec_has_memoize) {
            /* Key = "funcname|arg0_str|arg1_str|..." */
            int ck_len = 0;
            int written = snprintf(memo_cache_key, sizeof(memo_cache_key),
                                   "%s", fn->as.func.name);
            if (written > 0)
                ck_len = (written < (int)sizeof(memo_cache_key) - 1)
                         ? written : (int)sizeof(memo_cache_key) - 1;
            for (int ai = 0; ai < argc && ck_len < (int)sizeof(memo_cache_key) - 1; ai++) {
                memo_cache_key[ck_len++] = '|';
                char* as = val_to_string(args[ai]);
                int   sl = (int)strlen(as);
                int avail = (int)sizeof(memo_cache_key) - 1 - ck_len;
                if (sl > avail) sl = avail;
                if (sl > 0) { memcpy(memo_cache_key + ck_len, as, (size_t)sl); ck_len += sl; }
                free(as);
            }
            memo_cache_key[ck_len] = '\0';

            snprintf(memo_cache_var, sizeof(memo_cache_var),
                     "__memo_cache__%s__", fn->as.func.name);
            memo_cache_map = env_get(vm->globals, memo_cache_var);
            if (!memo_cache_map || memo_cache_map->type != VAL_MAP) {
                Value* new_map = val_map_new();
                env_define(vm->globals, memo_cache_var, new_map);
                val_release(new_map);
                memo_cache_map = env_get(vm->globals, memo_cache_var);
            }
            if (memo_cache_map) {
                Value* cached = val_map_get(memo_cache_map, memo_cache_key);
                if (cached) return val_retain(cached); /* cache hit — skip execution */
            }
        }

        /* @profile — record start time */
        clock_t profile_start = 0;
        if (dec_has_profile) profile_start = clock();

        /* Compile the function body into a fresh chunk.
         * We synthesize a ND_PROGRAM-like compilation by iterating stmts. */
        Chunk func_chunk;
        chunk_init(&func_chunk);

        /* Build a temporary Compiler and compile each statement */
        {
            /* We use a small struct matching the one in compiler_bc.c.
             * Since that struct is file-scoped, we replicate just what we need. */
            Chunk* ch = &func_chunk;
            int had_error_local = 0;
            char local_err[256] = {0};

            /* We'll re-use bc_compile via a wrapper trick:
             * create a synthetic ND_PROGRAM node pointing to body_stmts. */
            ASTNode prog;
            memset(&prog, 0, sizeof(prog));
            prog.kind = ND_PROGRAM;
            prog.line = body_node->line;
            prog.as.program.stmts.items = body_stmts->items;
            prog.as.program.stmts.count = body_stmts->count;
            prog.as.program.stmts.cap   = body_stmts->cap;

            int ok = bc_compile(&prog, ch, local_err);
            if (!ok) {
                had_error_local = 1;
                local_err[255] = '\0';
            }
            if (had_error_local) {
                chunk_free(&func_chunk);
                vm_error(vm, line, "error compiling function body: %s", local_err);
                return val_null();
            }
        }

        /* Create a new environment for the function call */
        Env* call_env;
        if (fn->as.func.closure) {
            call_env = env_new(fn->as.func.closure);
        } else {
            call_env = env_new(vm->globals);
        }

        /* Bind parameters */
        for (int i = 0; i < fn->as.func.param_count; i++) {
            Value* v = (i < argc) ? val_retain(args[i]) : val_null();
            env_define(call_env, fn->as.func.param_names[i], v);
            val_release(v);
        }

        /* @quantum — re-bind numeric params as Fixed Spectons */
        if (dec_has_quantum) {
            for (int i = 0; i < fn->as.func.param_count && i < argc; i++) {
                Value* qa = args[i];
                if (qa->type == VAL_INT) {
                    uint8_t sv = (uint8_t)(((qa->as.integer % 10) + 10) % 10);
                    Value* qs  = val_spect(spect_fixed(sv));
                    env_define(call_env, fn->as.func.param_names[i], qs);
                    val_release(qs);
                } else if (qa->type == VAL_FLOAT) {
                    uint8_t sv = (uint8_t)((((int64_t)qa->as.number % 10) + 10) % 10);
                    Value* qs  = val_spect(spect_fixed(sv));
                    env_define(call_env, fn->as.func.param_names[i], qs);
                    val_release(qs);
                }
            }
        }

        /* Execute the compiled chunk in the new env */
        Value* ret = val_null();
        int ok = vm_execute(vm, &func_chunk, call_env, &ret);
        chunk_free(&func_chunk);
        env_release(call_env);

        if (!ok && vm->had_error) {
            val_release(ret);
            return val_null();
        }

        /* @profile — print elapsed time */
        if (dec_has_profile) {
            clock_t profile_end = clock();
            double elapsed_ms = 1000.0 * (double)(profile_end - profile_start)
                                / (double)CLOCKS_PER_SEC;
            printf("[PROF] '%s' finished in %.3f ms\n",
                   fn->as.func.name, elapsed_ms);
        }

        /* @memoize — store result in cache for future calls */
        if (dec_has_memoize) {
            /* Re-fetch map in case it was replaced during execution */
            memo_cache_map = env_get(vm->globals, memo_cache_var);
            if (memo_cache_map && memo_cache_map->type == VAL_MAP) {
                val_map_set(memo_cache_map, memo_cache_key, ret);
            }
        }

        /* probabilistic func: wrap numeric return in a Fixed Specton */
        if (body_node->kind == ND_FUNC_DEF &&
            body_node->as.func_def.is_probabilistic) {
            if (ret->type == VAL_INT) {
                uint8_t sv = (uint8_t)(((ret->as.integer % 10) + 10) % 10);
                Value* wrapped = val_spect(spect_fixed(sv));
                val_release(ret);
                return wrapped;
            } else if (ret->type == VAL_FLOAT) {
                uint8_t sv = (uint8_t)(((int64_t)ret->as.number % 10 + 10) % 10);
                Value* wrapped = val_spect(spect_fixed(sv));
                val_release(ret);
                return wrapped;
            }
        }

        /* @quantum: wrap numeric / Fixed Specton return as a Wave Specton */
        if (dec_has_quantum) {
            uint8_t idx = 0;
            int do_wrap = 0;
            if (ret->type == VAL_INT) {
                idx = (uint8_t)(((ret->as.integer % 10) + 10) % 10);
                do_wrap = 1;
            } else if (ret->type == VAL_FLOAT) {
                idx = (uint8_t)((((int64_t)ret->as.number % 10) + 10) % 10);
                do_wrap = 1;
            } else if (ret->type == VAL_SPECT && !spect_is_wave(ret->as.spect)) {
                idx = spect_collapse(ret->as.spect);
                do_wrap = 1;
            }
            if (do_wrap) {
                float wts[10] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                                 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
                wts[idx] = 1.0f;
                Value* wrapped = val_spect(spect_wave(wts));
                val_release(ret);
                return wrapped;
            }
        }

        return ret;
    }

    vm_error(vm, line, "attempt to call non-function value of type %s",
             val_type_name(fn->type));
    return val_null();
}

/* =========================================================================
 * F.2 — JIT-lite: hot back-edge detection + peephole rewriter
 *
 * When OP_JUMP targets an earlier bytecode offset (loop back-edge) we
 * increment a per-chunk-offset hotness counter.  Once the counter reaches
 * JIT_THRESHOLD we run a one-shot peephole optimizer over the loop body
 * (the range [jump_target .. back_edge_pc]) and rewrite:
 *
 *   OP_PUSH_CONST idx ; OP_ADD   →  OP_ADD_INT_CONST idx ; OP_NOP ; OP_NOP
 *   OP_PUSH_CONST idx ; OP_SUB   →  OP_SUB_INT_CONST idx ; OP_NOP ; OP_NOP
 *
 * Each of the original two instructions occupies 3 bytes
 * (1-byte opcode + 2-byte operand).  The rewrite uses the first 3 bytes for
 * the new fused instruction and fills the second 3 bytes with OP_NOP so the
 * bytecode size stays constant and all jump targets remain valid.
 *
 * The rewrite happens in-place on the chunk's code array.  Each loop body is
 * rewritten at most once (tracked via the g_jit_done flag array).
 * ====================================================================== */

#define JIT_THRESHOLD   100
#define JIT_HOTNESS_MAX 65536

/* One hotness counter per bytecode offset (static: shared across vm_execute
 * invocations but that's fine — we want aggregate counts).                  */
static uint32_t g_hotness[JIT_HOTNESS_MAX];

/* Bit-flag: has this back-edge offset already been JIT-compiled? */
static uint8_t  g_jit_done[JIT_HOTNESS_MAX / 8 + 1];

#define JIT_DONE_GET(pc) \
    (g_jit_done[(pc) >> 3] & (1u << ((pc) & 7)))
#define JIT_DONE_SET(pc) \
    (g_jit_done[(pc) >> 3] |= (uint8_t)(1u << ((pc) & 7)))

/* jit_peephole — rewrite the bytecode in [loop_start, loop_end] in-place.
 * Returns the number of fused substitutions performed.                      */
static int jit_peephole(Chunk* chunk, int loop_start, int loop_end) {
    int n_fused = 0;
    uint8_t* code = chunk->code;
    int      cnt  = chunk->count;

    /* Walk byte-by-byte through the loop body.
     * Instructions have variable widths:
     *   1 byte  — zero-operand opcodes
     *   3 bytes — opcodes with one uint16_t operand
     *   5 bytes — OP_CALL_METHOD (two uint16_t operands)
     *   5+ bytes— OP_TRY_BEGIN, OP_IMPORT_MOD (we won't touch those)
     * We detect instruction boundaries by understanding the opcode table.   */

    int ip = loop_start;
    while (ip <= loop_end) {
        if (ip >= cnt) break;
        uint8_t op = code[ip];

        /* Look for: OP_PUSH_CONST idx2 (3 bytes) followed immediately by
         * OP_ADD or OP_SUB (1 byte).  We need ip+3 < loop_end+1 (room for both). */
        if (op == OP_PUSH_CONST && ip + 3 <= loop_end) {
            uint16_t cidx = (uint16_t)(code[ip+1] | (code[ip+2] << 8));
            uint8_t  next_op = code[ip + 3];

            if ((next_op == OP_ADD || next_op == OP_SUB) &&
                (int)cidx < chunk->const_count &&
                chunk->constants[cidx] &&
                chunk->constants[cidx]->type == VAL_INT) {

                uint8_t fused = (next_op == OP_ADD)
                                ? OP_ADD_INT_CONST
                                : OP_SUB_INT_CONST;

                /* Rewrite 3 bytes in-place:
                 *   [ip+0] = fused opcode
                 *   [ip+1] = cidx lo   (same as before)
                 *   [ip+2] = cidx hi   (same as before)
                 * Then patch the OP_ADD/OP_SUB byte at ip+3 to OP_NOP.     */
                code[ip]   = fused;
                /* ip+1 and ip+2 already carry cidx — no change needed      */
                code[ip+3] = OP_NOP;
                n_fused++;

                /* Advance past the 3-byte fused instruction; next iteration
                 * will handle OP_NOP (1 byte) naturally.                   */
                ip += 3;
                continue;
            }
        }

        /* Advance ip by the instruction's byte width */
        switch (op) {
            /* Zero-operand (1 byte) */
            case OP_PUSH_NULL:  case OP_PUSH_TRUE:  case OP_PUSH_FALSE:
            case OP_POP:        case OP_DUP:
            case OP_ADD:        case OP_SUB:        case OP_MUL:
            case OP_DIV:        case OP_MOD:        case OP_POW:
            case OP_FLOOR_DIV:  case OP_NEG:        case OP_NOT:
            case OP_EQ:         case OP_NEQ:        case OP_LT:
            case OP_GT:         case OP_LTE:        case OP_GTE:
            case OP_INDEX_GET:  case OP_INDEX_SET:
            case OP_SCOPE_PUSH: case OP_SCOPE_POP:
            case OP_HALT:       case OP_IN:
            case OP_RETURN:     case OP_TRY_END:
            case OP_RAISE:      case OP_RESULT_CHECK:
            case OP_SIG_CLEAR:  case OP_EMIT:
            case OP_EXPECT_FAIL:
            case OP_SPECT_RESONATE: case OP_SPECT_SPREAD: case OP_SPECT_INTERFERE:
            case OP_SPECT_COLLAPSE: case OP_SPECT_TO_WAVE:
            case OP_WRAP_SPREAD:    case OP_AWAIT:
            case OP_OBSERVE_SCOPE:
            case OP_NOP:
                ip += 1; break;

            /* One uint16_t operand (3 bytes) */
            case OP_PUSH_CONST: case OP_LOAD:       case OP_STORE:
            case OP_DEFINE:     case OP_JUMP:        case OP_JUMP_FALSE:
            case OP_JUMP_TRUE:  case OP_CALL:        case OP_MAKE_FUNC:
            case OP_MAKE_ARRAY: case OP_MAKE_LIST:   case OP_MAKE_MAP:
            case OP_GET_ATTR:   case OP_SET_ATTR:
            case OP_THINK_END:  case OP_CALL_SPREAD:
            case OP_ADD_INT_CONST: case OP_SUB_INT_CONST:
                ip += 3; break;

            /* Two uint16_t operands (5 bytes) */
            case OP_CALL_METHOD:
                ip += 5; break;

            /* OP_SLICE is 1 byte (no operand — pops 4 values from stack) */
            case OP_SLICE:
                ip += 1; break;

            /* OP_TRY_BEGIN: 1 + 4 = 5 bytes */
            case OP_TRY_BEGIN:
                ip += 5; break;

            /* OP_TEST_BEGIN: 1 + 4 = 5 bytes */
            case OP_TEST_BEGIN:
                ip += 5; break;

            /* OP_TEST_END: 1 byte */
            case OP_TEST_END:
                ip += 1; break;

            /* OP_THINK_BEGIN: 1 byte */
            case OP_THINK_BEGIN:
                ip += 1; break;

            /* OP_IMPORT_MOD: variable length — stop scanning, too complex  */
            case OP_IMPORT_MOD:
                goto done_scan;

            default:
                /* Unknown/variable-length opcode — bail out safely         */
                goto done_scan;
        }
    }
done_scan:;
    return n_fused;
}

/* =========================================================================
 * VmTryFrame — one entry in the per-execution-frame try/except stack.
 *
 * Pushed by OP_TRY_BEGIN, popped by OP_TRY_END (success) or by the error-
 * recovery path at the top of the main dispatch loop.
 * ====================================================================== */

typedef struct {
    int      handler_offset;  /* absolute byte offset of the except handler    */
    int      saved_sp;        /* value-stack depth at the time of TRY_BEGIN    */
    uint16_t exc_var_si;      /* string-pool index for the exc variable;
                                 0xFFFF = no binding (bare 'except:')          */
    Env*     saved_env;       /* current_env at the time of TRY_BEGIN          */
} VmTryFrame;

/* =========================================================================
 * vm_execute — inner execution loop
 *
 * Executes `chunk` in the given `call_env`.
 * Puts the return value (if any) into *ret_out (new reference).
 * Returns 1 on success, 0 on error.
 * ====================================================================== */

/* A.9: operator overloading helper — looks up method_name in a struct
 * instance's methods env and calls it.  Returns NULL (no error set) if
 * the method does not exist.  On success returns a new Value* reference. */
static Value* vm_try_op_overload(VM* vm, Value* left, Value* right,
                                  const char* method_name, int line) {
    if (left->type != VAL_STRUCT_INSTANCE) return NULL;
    Value* mfn = env_get(left->as.instance.methods, method_name);
    if (!mfn || mfn->type != VAL_FUNC) return NULL;
    Value* args[2] = { left, right };
    int argc = (right != NULL) ? 2 : 1;
    return vm_call_func(vm, mfn, args, argc, line);
}

static int vm_execute(VM* vm, Chunk* chunk, Env* call_env, Value** ret_out) {
    if (!chunk || chunk->count == 0) {
        *ret_out = val_null();
        return 1;
    }

    /* Save and restore VM state around recursive calls */
    Chunk*   saved_chunk = vm->chunk;
    uint8_t* saved_ip    = vm->ip;
    Env*     saved_env   = vm->current_env;
    int      saved_sp    = vm->sp;

    vm->chunk       = chunk;
    vm->ip          = chunk->code;
    vm->current_env = call_env;

    /* Per-frame try/except stack */
    VmTryFrame try_stack[16];
    int        try_sp = 0;

#define READ_BYTE()    (*vm->ip++)
#define READ_UINT16()  (vm->ip += 2, (uint16_t)(vm->ip[-2] | (vm->ip[-1] << 8)))
#define CURRENT_LINE() (chunk->lines[(int)(vm->ip - chunk->code - 1)])

    while (1) {
        /* ---- Error recovery ------------------------------------------ */
        if (vm->had_error) {
            if (try_sp > 0) {
                /* Pop the innermost try frame */
                VmTryFrame* tf = &try_stack[--try_sp];

                /* Save the error message before clearing it */
                char exc_msg[512];
                snprintf(exc_msg, sizeof(exc_msg), "%s", vm->error_msg);

                /* Clear the error so execution can continue */
                vm->had_error    = 0;
                vm->error_msg[0] = '\0';
                vm->error_line   = 0;

                /* Restore the value stack to the level before the try body */
                while (vm->sp > tf->saved_sp) {
                    val_release(vm_pop(vm));
                }

                /* Unwind any scopes that were pushed inside the try body */
                while (vm->current_env != tf->saved_env &&
                       vm->current_env != NULL) {
                    Env* inner   = vm->current_env;
                    vm->current_env = inner->parent;
                    env_release(inner);
                }

                /* Bind the exception variable in the restored environment */
                if (tf->exc_var_si != 0xFFFF &&
                    (int)tf->exc_var_si < chunk->str_count) {
                    Value* exc_val = val_str(exc_msg);
                    env_define(vm->current_env,
                               chunk->strings[tf->exc_var_si], exc_val);
                    val_release(exc_val);
                }

                /* Jump to the handler */
                vm->ip = chunk->code + tf->handler_offset;
                continue;
            } else {
                break; /* no handler — propagate the error upward */
            }
        }
        /* ---------------------------------------------------------------- */

        if (vm->ip >= chunk->code + chunk->count) break;

        uint8_t op = READ_BYTE();
        int     ln = chunk->lines[(int)(vm->ip - chunk->code - 1)];

        switch ((OpCode)op) {

        /* ---- Stack ---- */
        case OP_PUSH_CONST: {
            uint16_t idx = READ_UINT16();
            if (idx >= (uint16_t)chunk->const_count) {
                vm_error(vm, ln, "invalid constant index %u", (unsigned)idx);
                break;
            }
            vm_push(vm, val_retain(chunk->constants[idx]));
            break;
        }
        case OP_PUSH_NULL:  vm_push(vm, val_null());        break;
        case OP_PUSH_TRUE:  vm_push(vm, val_bool(1));       break;
        case OP_PUSH_FALSE: vm_push(vm, val_bool(0));       break;
        case OP_POP: {
            Value* v = vm_pop(vm);
            val_release(v);
            break;
        }
        case OP_DUP: {
            Value* top = vm_peek(vm, 0);
            vm_push(vm, val_retain(top));
            break;
        }

        /* ---- Variables ---- */
        case OP_LOAD: {
            uint16_t si = READ_UINT16();
            if (si >= (uint16_t)chunk->str_count) {
                vm_error(vm, ln, "invalid string index %u", (unsigned)si);
                break;
            }
            const char* name = chunk->strings[si];
            Value* v = env_get(vm->current_env, name);
            if (!v) {
                vm_error(vm, ln, "undefined variable '%s'", name);
                vm_push(vm, val_null());
                break;
            }
            vm_push(vm, val_retain(v));
            break;
        }
        case OP_STORE: {
            uint16_t si = READ_UINT16();
            if (si >= (uint16_t)chunk->str_count) {
                vm_error(vm, ln, "invalid string index %u", (unsigned)si);
                break;
            }
            const char* name = chunk->strings[si];
            Value* v = vm_peek(vm, 0);  /* leave on stack */
            /* Inside spawn/think: assignments are always local to prevent
             * leaking into the parent scope (matches interpreter's
             * spawn_depth gate). */
            if (vm->spawn_depth > 0) {
                env_define(vm->current_env, name, v);
            } else if (!env_set(vm->current_env, name, v)) {
                env_define(vm->current_env, name, v);
            }
            break;
        }
        case OP_DEFINE: {
            uint16_t si = READ_UINT16();
            if (si >= (uint16_t)chunk->str_count) {
                vm_error(vm, ln, "invalid string index %u", (unsigned)si);
                break;
            }
            const char* name = chunk->strings[si];
            Value* v = vm_pop(vm);
            env_define(vm->current_env, name, v);
            val_release(v);
            break;
        }

        /* ---- Arithmetic ---- */
        case OP_ADD: { Value* b = vm_pop(vm); Value* a = vm_pop(vm);
                       Value* ov = NULL;
                       if (a->type == VAL_STRUCT_INSTANCE)
                           ov = vm_try_op_overload(vm, a, b, "__add__", ln);
                       if (ov) vm_push(vm, ov);
                       else { vm_push(vm, arith_add(vm, a, b, ln)); }
                       val_release(a); val_release(b); break; }
        case OP_SUB: { Value* b = vm_pop(vm); Value* a = vm_pop(vm);
                       Value* ov = NULL;
                       if (a->type == VAL_STRUCT_INSTANCE)
                           ov = vm_try_op_overload(vm, a, b, "__sub__", ln);
                       if (ov) vm_push(vm, ov);
                       else { vm_push(vm, arith_sub(vm, a, b, ln)); }
                       val_release(a); val_release(b); break; }
        case OP_MUL: { Value* b = vm_pop(vm); Value* a = vm_pop(vm);
                       Value* ov = NULL;
                       if (a->type == VAL_STRUCT_INSTANCE)
                           ov = vm_try_op_overload(vm, a, b, "__mul__", ln);
                       if (ov) vm_push(vm, ov);
                       else { vm_push(vm, arith_mul(vm, a, b, ln)); }
                       val_release(a); val_release(b); break; }
        case OP_DIV: { Value* b = vm_pop(vm); Value* a = vm_pop(vm);
                       Value* ov = NULL;
                       if (a->type == VAL_STRUCT_INSTANCE)
                           ov = vm_try_op_overload(vm, a, b, "__div__", ln);
                       if (ov) vm_push(vm, ov);
                       else { vm_push(vm, arith_div(vm, a, b, ln)); }
                       val_release(a); val_release(b); break; }
        case OP_MOD: { Value* b = vm_pop(vm); Value* a = vm_pop(vm);
                       vm_push(vm, arith_mod(vm, a, b, ln));
                       val_release(a); val_release(b); break; }
        case OP_POW: { Value* b = vm_pop(vm); Value* a = vm_pop(vm);
                       vm_push(vm, arith_pow(vm, a, b, ln));
                       val_release(a); val_release(b); break; }
        case OP_FLOOR_DIV: { Value* b = vm_pop(vm); Value* a = vm_pop(vm);
                             vm_push(vm, arith_floor_div(vm, a, b, ln));
                             val_release(a); val_release(b); break; }
        case OP_NEG: { Value* a = vm_pop(vm);
                       if (a->type == VAL_INT)   vm_push(vm, val_int(-a->as.integer));
                       else if (a->type == VAL_FLOAT) vm_push(vm, val_float(-a->as.number));
                       else { vm_error(vm, ln, "unary '-' requires numeric type"); vm_push(vm, val_null()); }
                       val_release(a); break; }
        case OP_NOT: { Value* a = vm_pop(vm);
                       vm_push(vm, val_bool(!val_truthy(a)));
                       val_release(a); break; }

        /* ---- F.2 JIT-lite fused opcodes ---- */
        /* OP_ADD_INT_CONST: TOS (must be VAL_INT) += constants[operand].integer
         * Falls back to normal OP_PUSH_CONST + OP_ADD path on type mismatch. */
        case OP_ADD_INT_CONST: {
            uint16_t idx = READ_UINT16();
            if (idx < (uint16_t)chunk->const_count &&
                chunk->constants[idx] &&
                chunk->constants[idx]->type == VAL_INT) {
                Value* top = vm_peek(vm, 0);
                if (top && top->type == VAL_INT) {
                    /* Fast path: mutate in-place if ref_count == 1 */
                    int64_t addend = chunk->constants[idx]->as.integer;
                    if (top->ref_count == 1) {
                        top->as.integer += addend;
                    } else {
                        Value* old = vm_pop(vm);
                        Value* nv  = val_int(old->as.integer + addend);
                        val_release(old);
                        vm_push(vm, nv);
                    }
                    break;
                }
            }
            /* Fallback: simulate OP_PUSH_CONST + OP_ADD */
            if (idx < (uint16_t)chunk->const_count && chunk->constants[idx]) {
                vm_push(vm, val_retain(chunk->constants[idx]));
                Value* b = vm_pop(vm); Value* a = vm_pop(vm);
                vm_push(vm, arith_add(vm, a, b, ln));
                val_release(a); val_release(b);
            }
            break;
        }

        /* OP_SUB_INT_CONST: TOS (must be VAL_INT) -= constants[operand].integer */
        case OP_SUB_INT_CONST: {
            uint16_t idx = READ_UINT16();
            if (idx < (uint16_t)chunk->const_count &&
                chunk->constants[idx] &&
                chunk->constants[idx]->type == VAL_INT) {
                Value* top = vm_peek(vm, 0);
                if (top && top->type == VAL_INT) {
                    int64_t subtrahend = chunk->constants[idx]->as.integer;
                    if (top->ref_count == 1) {
                        top->as.integer -= subtrahend;
                    } else {
                        Value* old = vm_pop(vm);
                        Value* nv  = val_int(old->as.integer - subtrahend);
                        val_release(old);
                        vm_push(vm, nv);
                    }
                    break;
                }
            }
            /* Fallback: simulate OP_PUSH_CONST + OP_SUB */
            if (idx < (uint16_t)chunk->const_count && chunk->constants[idx]) {
                vm_push(vm, val_retain(chunk->constants[idx]));
                Value* b = vm_pop(vm); Value* a = vm_pop(vm);
                vm_push(vm, arith_sub(vm, a, b, ln));
                val_release(a); val_release(b);
            }
            break;
        }

        /* OP_NOP: no operation (filler byte inserted by JIT rewriter) */
        case OP_NOP:
            break;

        /* ---- Specton ---- */
        case OP_SPECT_RESONATE: {
            Value* b = vm_pop(vm); Value* a = vm_pop(vm);
            if (a->type == VAL_SPECT && b->type == VAL_SPECT)
                vm_push(vm, val_spect(spect_resonate(a->as.spect, b->as.spect)));
            else { vm_error(vm, ln, "resonate requires Specton operands"); vm_push(vm, val_null()); }
            val_release(a); val_release(b); break;
        }
        case OP_SPECT_SPREAD: {
            Value* b = vm_pop(vm); Value* a = vm_pop(vm);
            if (a->type == VAL_SPECT && b->type == VAL_SPECT)
                vm_push(vm, val_spect(spect_spread(a->as.spect, b->as.spect)));
            else { vm_error(vm, ln, "spread requires Specton operands"); vm_push(vm, val_null()); }
            val_release(a); val_release(b); break;
        }
        case OP_SPECT_INTERFERE: {
            Value* b = vm_pop(vm); Value* a = vm_pop(vm);
            if (a->type == VAL_SPECT && b->type == VAL_SPECT)
                vm_push(vm, val_spect(spect_interfere(a->as.spect, b->as.spect)));
            else { vm_error(vm, ln, "interfere requires Specton operands"); vm_push(vm, val_null()); }
            val_release(a); val_release(b); break;
        }
        case OP_SPECT_COLLAPSE: {
            Value* a = vm_pop(vm);
            if (a->type == VAL_SPECT)
                vm_push(vm, val_int((int64_t)spect_collapse(a->as.spect)));
            else { vm_error(vm, ln, "collapse requires Specton operand"); vm_push(vm, val_null()); }
            val_release(a); break;
        }
        case OP_SPECT_TO_WAVE: {
            Value* a = vm_pop(vm);
            if (a->type == VAL_SPECT)
                vm_push(vm, val_spect(spect_to_wave(a->as.spect)));
            else { vm_error(vm, ln, "to_wave requires Specton operand"); vm_push(vm, val_null()); }
            val_release(a); break;
        }

        /* ---- Compare ---- */
        case OP_EQ: {
            Value* b = vm_pop(vm); Value* a = vm_pop(vm);
            if (a->type == VAL_STRUCT_INSTANCE) {
                Value* ov = vm_try_op_overload(vm, a, b, "__eq__", ln);
                if (ov) { vm_push(vm, ov); }
                else { vm_push(vm, val_bool(val_equal(a, b))); }
            } else { vm_push(vm, val_bool(val_equal(a, b))); }
            val_release(a); val_release(b); break;
        }
        case OP_NEQ: {
            Value* b = vm_pop(vm); Value* a = vm_pop(vm);
            if (a->type == VAL_STRUCT_INSTANCE) {
                Value* ov = vm_try_op_overload(vm, a, b, "__eq__", ln);
                if (ov) { int t = val_truthy(ov); val_release(ov); vm_push(vm, val_bool(!t)); }
                else { vm_push(vm, val_bool(!val_equal(a, b))); }
            } else { vm_push(vm, val_bool(!val_equal(a, b))); }
            val_release(a); val_release(b); break;
        }
        case OP_LT: {
            Value* b = vm_pop(vm); Value* a = vm_pop(vm);
            if (a->type == VAL_STRUCT_INSTANCE) {
                Value* ov = vm_try_op_overload(vm, a, b, "__lt__", ln);
                if (ov) { vm_push(vm, ov); }
                else { vm_push(vm, val_bool(val_compare_lt(vm, a, b, ln))); }
            } else { vm_push(vm, val_bool(val_compare_lt(vm, a, b, ln))); }
            val_release(a); val_release(b); break;
        }
        case OP_GT: {
            Value* b = vm_pop(vm); Value* a = vm_pop(vm);
            if (a->type == VAL_STRUCT_INSTANCE) {
                Value* ov = vm_try_op_overload(vm, a, b, "__gt__", ln);
                if (ov) { vm_push(vm, ov); }
                else { vm_push(vm, val_bool(val_compare_gt(vm, a, b, ln))); }
            } else { vm_push(vm, val_bool(val_compare_gt(vm, a, b, ln))); }
            val_release(a); val_release(b); break;
        }
        case OP_LTE: {
            Value* b = vm_pop(vm); Value* a = vm_pop(vm);
            if (a->type == VAL_STRUCT_INSTANCE) {
                Value* ov = vm_try_op_overload(vm, a, b, "__le__", ln);
                if (ov) { vm_push(vm, ov); }
                else {
                    int lt = val_compare_lt(vm, a, b, ln);
                    int eq = val_equal(a, b);
                    vm_push(vm, val_bool(lt || eq));
                }
            } else {
                int lt = val_compare_lt(vm, a, b, ln);
                int eq = val_equal(a, b);
                vm_push(vm, val_bool(lt || eq));
            }
            val_release(a); val_release(b); break;
        }
        case OP_GTE: {
            Value* b = vm_pop(vm); Value* a = vm_pop(vm);
            if (a->type == VAL_STRUCT_INSTANCE) {
                Value* ov = vm_try_op_overload(vm, a, b, "__ge__", ln);
                if (ov) { vm_push(vm, ov); }
                else {
                    int gt = val_compare_gt(vm, a, b, ln);
                    int eq = val_equal(a, b);
                    vm_push(vm, val_bool(gt || eq));
                }
            } else {
                int gt = val_compare_gt(vm, a, b, ln);
                int eq = val_equal(a, b);
                vm_push(vm, val_bool(gt || eq));
            }
            val_release(a); val_release(b); break;
        }

        /* ---- Jumps ---- */
        case OP_JUMP: {
            uint16_t target = READ_UINT16();
            /* F.2 JIT-lite: detect back-edges (loop back-jumps).
             * The current ip already points past the 2-byte operand, so
             * "current pc" = ip - chunk->code.  A back-edge has target
             * strictly less than the pc of the OP_JUMP opcode itself,
             * which is ip - chunk->code - 3 (1 opcode + 2 operand bytes). */
            int cur_pc = (int)(vm->ip - chunk->code); /* pc after READ_UINT16 */
            int jump_pc = cur_pc - 3;                 /* pc of the OP_JUMP opcode */
            if (vm->jit_enabled &&
                (int)target < jump_pc &&
                jump_pc < JIT_HOTNESS_MAX) {
                g_hotness[jump_pc]++;
                if (g_hotness[jump_pc] == JIT_THRESHOLD &&
                    !JIT_DONE_GET(jump_pc)) {
                    /* First time this back-edge goes hot — run the peephole */
                    int n = jit_peephole(chunk, (int)target, jump_pc - 1);
                    JIT_DONE_SET(jump_pc);
                    if (n > 0) {
                        /* Uncomment for debug: */
                        /* fprintf(stderr, "[JIT] hot loop @ pc=%d: %d fused ops\n",
                                   jump_pc, n); */
                        (void)n;
                    }
                }
            }
            vm->ip = chunk->code + target;
            break;
        }
        case OP_JUMP_FALSE: {
            uint16_t target = READ_UINT16();
            Value* cond = vm_pop(vm);
            int truthy = val_truthy(cond);
            val_release(cond);
            if (!truthy) vm->ip = chunk->code + target;
            break;
        }
        case OP_JUMP_TRUE: {
            uint16_t target = READ_UINT16();
            Value* cond = vm_pop(vm);
            int truthy = val_truthy(cond);
            val_release(cond);
            if (truthy) vm->ip = chunk->code + target;
            break;
        }

        /* ---- Functions ---- */
        case OP_MAKE_FUNC: {
            uint16_t ci = READ_UINT16();
            if (ci >= (uint16_t)chunk->const_count) {
                vm_error(vm, ln, "invalid constant index for MAKE_FUNC");
                break;
            }
            /* Retrieve the function constant, set its closure to current env */
            Value* fn_template = chunk->constants[ci];
            if (fn_template->type != VAL_FUNC) {
                vm_error(vm, ln, "MAKE_FUNC constant is not a function");
                break;
            }
            /* Create a new value with the closure bound to current env */
            Value* fn = val_func(fn_template->as.func.name,
                                 fn_template->as.func.param_names,
                                 fn_template->as.func.param_count,
                                 fn_template->as.func.body,
                                 vm->current_env,
                                 fn_template->as.func.is_method);
            fn->as.func.is_async = fn_template->as.func.is_async;
            vm_push(vm, fn);
            break;
        }
        case OP_RETURN: {
            Value* ret_val = vm_pop(vm);
            /* Release inner scope envs (pushed by OP_SCOPE_PUSH), but stop at
             * call_env — that is the frame's base env owned by the caller. */
            while (vm->current_env != call_env && vm->current_env != NULL) {
                Env* inner = vm->current_env;
                Env* outer = inner->parent;
                vm->current_env = outer;
                env_release(inner);
            }
            /* Pop any extra values that were on the stack in this frame */
            while (vm->sp > saved_sp) {
                Value* v = vm_pop(vm);
                val_release(v);
            }
            vm->chunk       = saved_chunk;
            vm->ip          = saved_ip;
            vm->current_env = saved_env;
            *ret_out = ret_val; /* caller owns this */
            return 1;
        }
        case OP_CALL: {
            uint16_t argc_u = READ_UINT16();
            int argc_i = (int)argc_u;

            /* Pop args (last arg at TOS) */
            Value** args_arr = (Value**)malloc((size_t)(argc_i > 0 ? argc_i : 1) * sizeof(Value*));
            if (!args_arr) { vm_error(vm, ln, "out of memory"); break; }
            for (int i = argc_i - 1; i >= 0; i--) {
                args_arr[i] = vm_pop(vm);
            }
            Value* callee = vm_pop(vm);
            int is_async_call = (callee->type == VAL_FUNC) && callee->as.func.is_async;

            Value* result = vm_call_func(vm, callee, args_arr, argc_i, ln);

            /* Async functions wrap their return value in a Future map */
            if (is_async_call && result && !vm->had_error) {
                Value* future = val_map_new();
                val_map_set_own(future, "__type__", val_str("Future"));
                val_map_set(future, "__value__", result);
                val_release(result);
                result = future;
            }

            for (int i = 0; i < argc_i; i++) val_release(args_arr[i]);
            free(args_arr);
            val_release(callee);

            vm_push(vm, result ? result : val_null());
            break;
        }

        /* ---- Methods ---- */
        case OP_CALL_METHOD: {
            /* Encoding: name_idx (2 bytes) + argc (2 bytes) */
            uint16_t name_idx = (uint16_t)(vm->ip[0] | (vm->ip[1] << 8));
            vm->ip += 2;
            uint16_t argc_u = (uint16_t)(vm->ip[0] | (vm->ip[1] << 8));
            vm->ip += 2;
            int argc_i = (int)argc_u;

            if (name_idx >= (uint16_t)chunk->str_count) {
                vm_error(vm, ln, "invalid string index for CALL_METHOD");
                break;
            }
            const char* method_name = chunk->strings[name_idx];

            /* Pop args */
            Value** margs = (Value**)malloc((size_t)(argc_i > 0 ? argc_i : 1) * sizeof(Value*));
            if (!margs) { vm_error(vm, ln, "out of memory"); break; }
            for (int i = argc_i - 1; i >= 0; i--) {
                margs[i] = vm_pop(vm);
            }
            Value* obj = vm_pop(vm);

            Value* result = vm_call_method(vm, obj, method_name, margs, argc_i, ln);

            for (int i = 0; i < argc_i; i++) val_release(margs[i]);
            free(margs);
            val_release(obj);

            vm_push(vm, result ? result : val_null());
            break;
        }

        /* ---- Collections ---- */
        case OP_MAKE_ARRAY: {
            /* Legacy: creates a Specton VAL_ARRAY from n stack items.
             * Used only for explicit Specton array literals (~{...}~).
             * Regular Python-style [1,2,3] literals use OP_MAKE_LIST. */
            uint16_t n = READ_UINT16();
            SpectArray* arr = sarray_alloc((size_t)n);
            /* Pop values in reverse order */
            for (int i = (int)n - 1; i >= 0; i--) {
                Value* v = vm_pop(vm);
                Specton s;
                if (v->type == VAL_SPECT)  s = v->as.spect;
                else if (v->type == VAL_INT)    s = spect_fixed((uint8_t)(v->as.integer % 10));
                else if (v->type == VAL_FLOAT)  s = spect_fixed((uint8_t)((int64_t)v->as.number % 10));
                else s = spect_fixed(0);
                sarray_set(arr, (size_t)i, s);
                val_release(v);
            }
            vm_push(vm, val_array(arr));
            break;
        }
        case OP_MAKE_LIST: {
            /* Create a Python-style VAL_LIST from n stack items. */
            uint16_t n = READ_UINT16();
            Value* lst = val_list_new();
            /* Items pushed left-to-right; pop in reverse to restore order */
            Value** tmp = (Value**)malloc((size_t)(n > 0 ? n : 1) * sizeof(Value*));
            if (!tmp) { vm_error(vm, ln, "out of memory for MAKE_LIST"); val_release(lst); break; }
            for (int i = (int)n - 1; i >= 0; i--)
                tmp[i] = vm_pop(vm);
            for (int i = 0; i < (int)n; i++) {
                val_list_append(lst, tmp[i]);
                val_release(tmp[i]);
            }
            free(tmp);
            vm_push(vm, lst);
            break;
        }
        case OP_MAKE_MAP: {
            /* Stack (bottom→top): k0, v0, k1, v1, ..., kn-1, vn-1 */
            uint16_t n_pairs = READ_UINT16();
            Value* map = val_map_new();
            /* Pop all 2*n_pairs items in reverse order into a temp buffer */
            int total_kv = (int)(2 * n_pairs);
            Value** kv_buf = (Value**)malloc((size_t)(total_kv > 0 ? total_kv : 1) * sizeof(Value*));
            if (!kv_buf) { vm_error(vm, ln, "out of memory for MAKE_MAP"); val_release(map); break; }
            for (int i = total_kv - 1; i >= 0; i--)
                kv_buf[i] = vm_pop(vm);
            for (int i = 0; i < (int)n_pairs; i++) {
                Value* k = kv_buf[2 * i];
                Value* v = kv_buf[2 * i + 1];
                if (k->type == VAL_STR) {
                    val_map_set(map, k->as.string, v);
                } else {
                    char* ks = val_to_string(k);
                    val_map_set(map, ks, v);
                    free(ks);
                }
                val_release(k);
                val_release(v);
            }
            free(kv_buf);
            vm_push(vm, map);
            break;
        }
        case OP_INDEX_GET: {
            Value* idx = vm_pop(vm);
            Value* obj = vm_pop(vm);
            Value* result = vm_index_get(vm, obj, idx, ln);
            val_release(obj);
            val_release(idx);
            vm_push(vm, result);
            break;
        }
        case OP_INDEX_SET: {
            /* Stack (bottom to top): value, obj, index */
            Value* idx    = vm_pop(vm);
            Value* obj    = vm_pop(vm);
            Value* newval = vm_pop(vm);
            vm_index_set(vm, obj, idx, newval, ln);
            val_release(newval);
            val_release(obj);
            val_release(idx);
            break;
        }
        case OP_GET_ATTR: {
            uint16_t si = READ_UINT16();
            if (si >= (uint16_t)chunk->str_count) {
                vm_error(vm, ln, "invalid string index for GET_ATTR"); break;
            }
            Value* obj = vm_pop(vm);
            Value* result = vm_get_attr(vm, obj, chunk->strings[si], ln);
            val_release(obj);
            vm_push(vm, result);
            break;
        }
        case OP_SET_ATTR: {
            uint16_t si = READ_UINT16();
            if (si >= (uint16_t)chunk->str_count) {
                vm_error(vm, ln, "invalid string index for SET_ATTR"); break;
            }
            Value* obj    = vm_pop(vm);
            Value* newval = vm_pop(vm);
            vm_set_attr(vm, obj, chunk->strings[si], newval, ln);
            val_release(obj);
            val_release(newval);
            break;
        }

        /* ---- Scope ---- */
        case OP_SCOPE_PUSH: {
            Env* child = env_new(vm->current_env);
            /* We store the old env pointer by pushing a NULL sentinel on the
             * value stack is not ideal; instead we track scopes via the env
             * parent chain and restore on SCOPE_POP by walking to parent. */
            /* Push sentinel to mark scope boundary */
            (void)child;
            /* Actually we update current_env and use a sentinel on the stack */
            vm->current_env = child;
            /* Push NULL marker so SCOPE_POP knows where to stop — but that
             * complicates the stack.  Instead, we just use env parent chain: */
            break;
        }
        case OP_SCOPE_POP: {
            Env* inner = vm->current_env;
            Env* outer = inner->parent;
            if (outer) {
                vm->current_env = outer;
                env_release(inner);
            }
            break;
        }

        /* ---- Membership ---- */
        case OP_IN: {
            /* Stack (bottom→top): item, container */
            Value* container = vm_pop(vm);
            Value* item      = vm_pop(vm);
            int found = 0;
            if (container->type == VAL_STR && item->type == VAL_STR) {
                found = (strstr(container->as.string, item->as.string) != NULL);
            } else if (container->type == VAL_LIST) {
                found = val_list_contains(container, item);
            } else if (container->type == VAL_MAP) {
                if (item->type == VAL_STR) {
                    found = val_map_has(container, item->as.string);
                } else {
                    char* k = val_to_string(item);
                    found = val_map_has(container, k);
                    free(k);
                }
            } else {
                vm_error(vm, ln, "unsupported operand type for 'in': %s",
                         val_type_name(container->type));
            }
            val_release(container);
            val_release(item);
            vm_push(vm, val_bool(found));
            break;
        }

        /* ---- Try / except ---- */
        case OP_TRY_BEGIN: {
            /* Read the 4-byte payload manually (not via READ_UINT16 macro,
             * to keep things explicit and avoid the macro's side-effects). */
            if (vm->ip + 4 > chunk->code + chunk->count) {
                vm_error(vm, ln, "truncated OP_TRY_BEGIN instruction");
                break;
            }
            uint16_t handler_off = (uint16_t)(vm->ip[0] | (vm->ip[1] << 8));
            vm->ip += 2;
            uint16_t exc_var_si  = (uint16_t)(vm->ip[0] | (vm->ip[1] << 8));
            vm->ip += 2;

            if (try_sp >= 16) {
                vm_error(vm, ln, "too many nested try blocks (max 16)");
                break;
            }
            VmTryFrame* tf  = &try_stack[try_sp++];
            tf->handler_offset = (int)handler_off;
            tf->saved_sp       = vm->sp;
            tf->exc_var_si     = exc_var_si;
            tf->saved_env      = vm->current_env;
            break;
        }
        case OP_TRY_END: {
            /* Success path: deactivate the innermost try frame */
            if (try_sp > 0) try_sp--;
            break;
        }

        /* ---- Module import ---- */
        case OP_IMPORT_MOD: {
            /* Encoding: mod_si(2) + alias_si(2) + name_count(1) + name_si[](2 each) */
            if (vm->ip + 5 > chunk->code + chunk->count) {
                vm_error(vm, ln, "truncated OP_IMPORT_MOD instruction");
                break;
            }
            uint16_t mod_si   = (uint16_t)(vm->ip[0] | (vm->ip[1] << 8)); vm->ip += 2;
            uint16_t alias_si = (uint16_t)(vm->ip[0] | (vm->ip[1] << 8)); vm->ip += 2;
            uint8_t  nc       = *vm->ip++;                                 /* name_count */
            if ((int)mod_si >= chunk->str_count) {
                vm->ip += (int)nc * 2;  /* skip name list */
                vm_error(vm, ln, "OP_IMPORT_MOD: invalid module name index %d", (int)mod_si);
                break;
            }
            /* Read selective name strings — check bounds per slot           */
            const char* sel_names[8];
            int sel_nc = (nc <= 8) ? (int)nc : 8;
            int names_ok = 1;
            for (int i = 0; i < sel_nc; i++) {
                if (vm->ip + 2 > chunk->code + chunk->count) {
                    /* Truncated bytecode — treat as error, not silent skip  */
                    names_ok = 0;
                    break;
                }
                uint16_t nsi = (uint16_t)(vm->ip[0] | (vm->ip[1] << 8)); vm->ip += 2;
                sel_names[i] = ((int)nsi < chunk->str_count) ? chunk->strings[nsi] : "";
            }
            if (!names_ok) {
                vm_error(vm, ln, "truncated OP_IMPORT_MOD name list");
                break;
            }
            if (nc > 8) {
                /* Skip any overflow slots (shouldn't happen with cap=8 in compiler) */
                int extra = (int)nc - 8;
                if (vm->ip + extra * 2 <= chunk->code + chunk->count)
                    vm->ip += extra * 2;
            }

            const char* mod_name = chunk->strings[mod_si];
            /* Build a minimal stub Interpreter so modules_load can call
             * interp_retain_module_ast / interp_error without crashing.    */
            Interpreter stub;
            memset(&stub, 0, sizeof(stub));
            stub.globals     = vm->globals;
            stub.current_env = vm->globals;
            stub.signal      = SIG_NONE;
            stub.sim_mode    = vm->sim_mode;
            /* Propagate source_dir so file-based imports resolve relative paths */
            strncpy(stub.source_dir, vm->source_dir, sizeof(stub.source_dir)-1);
            char mod_err[256] = {0};
            /* Pass selective names only if name_count > 0 */
            int ok = modules_load(&stub, vm->globals, mod_name,
                                  (sel_nc > 0) ? sel_names : NULL, sel_nc, mod_err);
            if (!ok) {
                fprintf(stderr, "[WARN] import '%s' failed: %s\n", mod_name, mod_err);
            }
            /* Release any heap that modules_load may have accumulated on the
             * stub (retained_module_asts / retained_module_envs) — these are
             * normally released by interp_free but the stub is stack-allocated
             * so we must free them manually here.                             */
            free(stub.retained_module_asts);
            free(stub.retained_module_envs);
            /* Apply alias */
            if (ok && (int)alias_si < chunk->str_count && alias_si != mod_si) {
                const char* alias_name = chunk->strings[alias_si];
                Value* ns = env_get(vm->globals, mod_name);
                if (ns) env_define(vm->globals, alias_name, ns);
            }
            break;
        }

        /* ---- User exception ---- */
        case OP_RAISE: {
            /* Pop the exception message and trigger an error that the
             * nearest try/except frame will catch.                          */
            Value* exc = vm_pop(vm);
            char* msg  = val_to_string(exc);
            val_release(exc);
            vm_error(vm, ln, "%s", msg);
            free(msg);
            break;
        }

        /* ---- Result propagation ---- */
        case OP_RESULT_CHECK: {
            /* Inspect TOS:
             *   Specton        → probabilistic observe (original ? semantics)
             *   err-result map → early-return the err-result from this frame
             *   ok-result map  → unwrap: replace TOS with inner value
             *   null           → early-return err("null propagated")
             *   other          → no-op (leave TOS unchanged)                */
            Value* top = vm_peek(vm, 0);
            if (!top) break;

            if (top->type == VAL_SPECT) {
                /* Specton ? → probabilistic observe */
                Value* v = vm_pop(vm);
                vm_push(vm, val_int((int64_t)spect_observe(v->as.spect)));
                val_release(v);
                break;
            }

            if (top->type == VAL_MAP) {
                Value* flag = val_map_get(top, "__ok__");
                int is_result = (flag && flag->type == VAL_BOOL);
                if (!is_result) break;  /* not a result map, leave TOS alone */

                if (flag->as.boolean) {
                    /* ok(v) → unwrap: pop map, push inner value             */
                    Value* ok_map = vm_pop(vm);
                    Value* inner  = val_map_get(ok_map, "value");
                    vm_push(vm, inner ? val_retain(inner) : val_null());
                    val_release(ok_map);
                    break;
                }
                /* err result → early return from this function frame.
                 * Perform the same cleanup as OP_RETURN (we're in the same
                 * scope so all the saved_* locals are accessible).          */
                Value* err_map = vm_pop(vm);   /* the err-result to return   */
                while (vm->current_env != call_env && vm->current_env != NULL) {
                    Env* inner = vm->current_env;
                    vm->current_env = inner->parent;
                    env_release(inner);
                }
                while (vm->sp > saved_sp) val_release(vm_pop(vm));
                vm->chunk       = saved_chunk;
                vm->ip          = saved_ip;
                vm->current_env = saved_env;
                *ret_out = err_map;   /* caller receives the err-result      */
                return 1;
            }

            if (top->type == VAL_NULL) {
                /* null? → early return err("null propagated")               */
                val_release(vm_pop(vm));
                Value* null_err = val_map_new();
                /* val_map_set retains its value argument — release our local
                 * reference afterwards so the map is the sole owner.        */
                {
                    Value* t1 = val_bool(0);
                    val_map_set(null_err, "__ok__", t1);
                    val_release(t1);
                    Value* t2 = val_str("null value propagated with ?");
                    val_map_set(null_err, "error", t2);
                    val_release(t2);
                }
                while (vm->current_env != call_env && vm->current_env != NULL) {
                    Env* inner = vm->current_env;
                    vm->current_env = inner->parent;
                    env_release(inner);
                }
                while (vm->sp > saved_sp) val_release(vm_pop(vm));
                vm->chunk       = saved_chunk;
                vm->ip          = saved_ip;
                vm->current_env = saved_env;
                *ret_out = null_err;
                return 1;
            }
            /* All other types: no-op */
            break;
        }

        /* ---- Tier 3: agentic primitives ---- */

        /* Clear non-error control signals — at end of spawn/think bodies the
         * interpreter swallows RETURN/BREAK/CONTINUE so they don't propagate
         * out of the isolated block. ERROR is preserved. */
        case OP_SIG_CLEAR:
            /* The VM uses had_error for errors; other signals don't escape
             * single-chunk execution the same way as the interpreter. This
             * is a no-op placeholder kept for symmetry / future use.       */
            break;

        /* Begin a `think` block: clear think_emit, push isolated scope */
        case OP_THINK_BEGIN: {
            if (vm->think_emit) { val_release(vm->think_emit); vm->think_emit = NULL; }
            Env* child = env_new(vm->current_env);
            vm->current_env = child;
            vm->spawn_depth++;
            break;
        }

        /* End a `think` block: pop scope; if name_si != 0xFFFF, bind name
         * in the *outer* (just-restored) scope to the emitted value.       */
        case OP_THINK_END: {
            uint16_t name_si = READ_UINT16();

            /* Pop the inner scope */
            if (vm->current_env && vm->current_env->parent) {
                Env* inner = vm->current_env;
                vm->current_env = inner->parent;
                env_release(inner);
            }
            if (vm->spawn_depth > 0) vm->spawn_depth--;

            /* Optional named binding */
            if (name_si != 0xFFFF && name_si < (uint16_t)chunk->str_count) {
                const char* nm = chunk->strings[name_si];
                Value* v = vm->think_emit ? val_retain(vm->think_emit) : val_null();
                env_define(vm->current_env, nm, v);
                val_release(v);
            }
            /* think_emit lingers — next OP_THINK_BEGIN will clear it */
            break;
        }

        /* `emit expr` — pop TOS into vm->think_emit (releasing previous) */
        case OP_EMIT: {
            Value* v = vm_pop(vm);
            if (vm->think_emit) val_release(vm->think_emit);
            vm->think_emit = v;   /* takes ownership of the popped reference */
            break;
        }

        /* Begin a `test "desc":` block.
         * Encoding after opcode: desc_si (2 bytes LE) + skip_offset (2 LE).
         * In test mode: print "[TEST] desc ... ", snapshot fail count.
         * Otherwise: jump past the body via skip_offset.                   */
        case OP_TEST_BEGIN: {
            uint16_t desc_si     = READ_UINT16();
            uint16_t skip_offset = READ_UINT16();
            if (!vm->test_mode) {
                vm->ip = chunk->code + skip_offset;
                break;
            }
            const char* desc = (desc_si < (uint16_t)chunk->str_count)
                             ? chunk->strings[desc_si] : "<test>";
            strncpy(vm->test_desc, desc, sizeof(vm->test_desc) - 1);
            vm->test_desc[sizeof(vm->test_desc) - 1] = '\0';
            vm->test_entry_fail = vm->tests_failed;
            printf("[TEST] %s ... ", desc);
            fflush(stdout);
            break;
        }

        /* expect failure path increments the fail counter so a surrounding
         * test block can detect the failure even when no exception is raised. */
        case OP_EXPECT_FAIL:
            vm->tests_failed++;
            break;

        /* End a `test` block: print PASS or FAIL and update counters.
         * (If TEST_BEGIN jumped past the body, this opcode is never reached.) */
        case OP_TEST_END: {
            if (vm->had_error) {
                printf("FAIL (%s)\n", vm->error_msg);
                vm->tests_failed++;
                /* Swallow the error so subsequent tests still run */
                vm->had_error = 0;
                vm->error_msg[0] = '\0';
            } else if (vm->tests_failed > vm->test_entry_fail) {
                /* Inner expect failed but didn't set had_error */
                printf("FAIL\n");
            } else {
                printf("PASS\n");
                vm->tests_passed++;
            }
            break;
        }

        /* ---- Control ---- */
        case OP_HALT:
            goto done;

        /* ---- Slice ---- */
        case OP_SLICE: {
            Value* step_v  = vm_pop(vm);
            Value* stop_v  = vm_pop(vm);
            Value* start_v = vm_pop(vm);
            Value* obj     = vm_pop(vm);

            int64_t start_i = 0, stop_i = 0, step_i = 1;
            int start_given = (start_v->type != VAL_NULL);
            int stop_given  = (stop_v->type  != VAL_NULL);
            int step_given  = (step_v->type  != VAL_NULL);

            if (start_given) start_i = (start_v->type == VAL_INT) ? start_v->as.integer : (int64_t)start_v->as.number;
            if (stop_given)  stop_i  = (stop_v->type  == VAL_INT) ? stop_v->as.integer  : (int64_t)stop_v->as.number;
            if (step_given)  step_i  = (step_v->type  == VAL_INT) ? step_v->as.integer  : (int64_t)step_v->as.number;
            (void)step_given;

            val_release(step_v); val_release(stop_v); val_release(start_v);

            if (step_i == 0) { vm_error(vm, ln, "slice step cannot be zero"); val_release(obj); break; }

            if (obj->type == VAL_LIST) {
                int64_t len = (int64_t)obj->as.list->length;
                if (!start_given) start_i = (step_i > 0) ? 0 : len - 1;
                if (!stop_given)  stop_i  = (step_i > 0) ? len : -(len + 1);
                if (start_i < 0) start_i = len + start_i;
                if (stop_i  < 0) stop_i  = len + stop_i;
                if (step_i > 0) {
                    if (start_i < 0) start_i = 0; if (start_i > len) start_i = len;
                    if (stop_i  < 0) stop_i  = 0; if (stop_i  > len) stop_i  = len;
                } else {
                    if (start_i >= len) start_i = len - 1; if (start_i < -1) start_i = -1;
                }
                Value* result = val_list_new();
                int64_t ci = start_i;
                while (step_i > 0 ? (ci < stop_i) : (ci > stop_i)) {
                    if (ci >= 0 && ci < len) {
                        Value* item = obj->as.list->items[ci];
                        val_list_append(result, item ? val_retain(item) : val_null());
                    }
                    ci += step_i;
                }
                val_release(obj);
                vm_push(vm, result);
            } else if (obj->type == VAL_STR) {
                const char* sv = obj->as.string ? obj->as.string : "";
                int64_t len = (int64_t)strlen(sv);
                if (!start_given) start_i = (step_i > 0) ? 0 : len - 1;
                if (!stop_given)  stop_i  = (step_i > 0) ? len : -(len + 1);
                if (start_i < 0) start_i = len + start_i;
                if (stop_i  < 0) stop_i  = len + stop_i;
                if (step_i > 0) {
                    if (start_i < 0) start_i = 0; if (start_i > len) start_i = len;
                    if (stop_i  < 0) stop_i  = 0; if (stop_i  > len) stop_i  = len;
                } else {
                    if (start_i >= len) start_i = len - 1; if (start_i < -1) start_i = -1;
                }
                size_t buf_cap = 64;
                char* buf = (char*)malloc(buf_cap);
                size_t buf_len = 0;
                if (buf) {
                    int64_t ci2 = start_i;
                    while (step_i > 0 ? (ci2 < stop_i) : (ci2 > stop_i)) {
                        if (ci2 >= 0 && ci2 < len) {
                            if (buf_len + 2 >= buf_cap) { buf_cap *= 2; char* nb = (char*)realloc(buf, buf_cap); if (nb) buf = nb; }
                            buf[buf_len++] = sv[ci2];
                        }
                        ci2 += step_i;
                    }
                    buf[buf_len] = '\0';
                }
                val_release(obj);
                vm_push(vm, buf ? val_str_own(buf) : val_str(""));
            } else {
                vm_error(vm, ln, "slice requires list or string, got %s", val_type_name(obj->type));
                val_release(obj);
            }
            break;
        }

        /* ---- Observe scope ---- */
        case OP_OBSERVE_SCOPE: {
            /* Collapse all Wave Spectons in the current scope chain */
            Env* env_walk = vm->current_env;
            while (env_walk) {
                for (int bi = 0; bi < ENV_BUCKETS; bi++) {
                    EnvEntry* entry = env_walk->buckets[bi];
                    while (entry) {
                        Value* vv = entry->val;
                        if (vv && vv->type == VAL_SPECT && spect_is_wave(vv->as.spect)) {
                            uint8_t cval = spect_collapse(vv->as.spect);
                            Value* fixed_v = val_spect(spect_fixed(cval));
                            val_release(entry->val);
                            entry->val = fixed_v;
                        }
                        entry = entry->next;
                    }
                }
                env_walk = env_walk->parent;
            }
            break;
        }

        case OP_WRAP_SPREAD: {
            /* Wrap TOS (a list) in a VAL_SPREAD_SENTINEL so OP_CALL_SPREAD
             * can identify and expand it. */
            Value* lst = vm_pop(vm);
            Value* sentinel = val_spread_sentinel(lst);
            val_release(lst);
            vm_push(vm, sentinel);
            break;
        }

        case OP_CALL_SPREAD: {
            /* Like OP_CALL but expands VAL_SPREAD_SENTINEL entries in args. */
            uint16_t argc_u = READ_UINT16();
            int argc_i = (int)argc_u;

            /* Pop the raw args (some may be spread sentinels) */
            Value** raw = (Value**)malloc((size_t)(argc_i > 0 ? argc_i : 1) * sizeof(Value*));
            if (!raw) { vm_error(vm, ln, "out of memory"); break; }
            for (int i = argc_i - 1; i >= 0; i--) {
                raw[i] = vm_pop(vm);
            }
            Value* callee = vm_pop(vm);

            /* Expand sentinels to build final args array */
            int real_argc = 0;
            int cap = argc_i + 8;
            Value** args_arr = (Value**)malloc((size_t)cap * sizeof(Value*));
            if (!args_arr) {
                for (int i = 0; i < argc_i; i++) val_release(raw[i]);
                free(raw);
                val_release(callee);
                vm_error(vm, ln, "out of memory");
                break;
            }
            for (int i = 0; i < argc_i; i++) {
                Value* a = raw[i];
                if (a && a->type == VAL_SPREAD_SENTINEL) {
                    Value* lst = a->as.spread_list;
                    int n = lst ? lst->as.list->length : 0;
                    while (real_argc + n > cap) {
                        cap *= 2;
                        args_arr = (Value**)realloc(args_arr, (size_t)cap * sizeof(Value*));
                        if (!args_arr) { vm_error(vm, ln, "out of memory"); goto spread_cleanup; }
                    }
                    for (int j = 0; j < n; j++) {
                        args_arr[real_argc++] = val_retain(lst->as.list->items[j]);
                    }
                    val_release(a);
                } else {
                    if (real_argc >= cap) {
                        cap *= 2;
                        args_arr = (Value**)realloc(args_arr, (size_t)cap * sizeof(Value*));
                        if (!args_arr) { vm_error(vm, ln, "out of memory"); goto spread_cleanup; }
                    }
                    args_arr[real_argc++] = a;
                }
            }
            free(raw);

            {
                Value* result = vm_call_func(vm, callee, args_arr, real_argc, ln);
                for (int i = 0; i < real_argc; i++) val_release(args_arr[i]);
                free(args_arr);
                val_release(callee);
                vm_push(vm, result ? result : val_null());
            }
            break;

        spread_cleanup:
            free(raw);
            val_release(callee);
            break;
        }

        /* ---- Async / await ---- */
        case OP_AWAIT: {
            Value* v = vm_pop(vm);
            /* If it's a Future map {__type__: "Future", __value__: x}, unwrap it */
            if (v && v->type == VAL_MAP) {
                Value* type_tag = val_map_get(v, "__type__");
                if (type_tag && type_tag->type == VAL_STR &&
                    strcmp(type_tag->as.string, "Future") == 0) {
                    Value* inner = val_map_get(v, "__value__");
                    Value* result = inner ? val_retain(inner) : val_null();
                    val_release(v);
                    vm_push(vm, result);
                    break;
                }
            }
            /* If it's an async function, call it and push result */
            if (v && v->type == VAL_FUNC && v->as.func.is_async) {
                Value* result = vm_call_func(vm, v, NULL, 0, ln);
                val_release(v);
                vm_push(vm, result ? result : val_null());
                break;
            }
            /* Otherwise push as-is */
            vm_push(vm, v);
            break;
        }

        default:
            vm_error(vm, ln, "unknown opcode %d", (int)op);
            break;
        }
    }

done:;
    /* Release inner scope envs pushed by OP_SCOPE_PUSH that weren't popped
     * (e.g. early exit via OP_HALT or error). Stop at call_env — the frame's
     * base env is owned by the caller and must not be released here. */
    while (vm->current_env != call_env && vm->current_env != NULL) {
        Env* inner = vm->current_env;
        Env* outer = inner->parent;
        vm->current_env = outer;
        env_release(inner);
    }

    /* Collect any remaining values on the stack frame and use the top as
     * the implicit return value. */
    Value* implicit_ret = val_null();
    if (vm->sp > saved_sp) {
        implicit_ret = vm_pop(vm);
        /* Discard remaining stack items from this frame */
        while (vm->sp > saved_sp) {
            val_release(vm_pop(vm));
        }
    }

    vm->chunk       = saved_chunk;
    vm->ip          = saved_ip;
    vm->current_env = saved_env;

    *ret_out = implicit_ret;

#undef READ_BYTE
#undef READ_UINT16
#undef CURRENT_LINE

    return vm->had_error ? 0 : 1;
}

/* =========================================================================
 * vm_new / vm_free
 * ====================================================================== */

VM* vm_new(void) {
    VM* vm = (VM*)calloc(1, sizeof(VM));
    if (!vm) {
        fprintf(stderr, "fatal: out of memory allocating VM\n");
        exit(1);
    }
    vm->globals     = env_new(NULL);
    vm->current_env = vm->globals;
    vm->sp          = 0;
    vm->sim_mode    = 0;
    vm->had_error   = 0;
    vm->error_line  = 0;
    vm->error_msg[0] = '\0';
    vm->chunk       = NULL;
    vm->ip          = NULL;
    vm->jit_enabled = 1;  /* F.2: JIT-lite enabled by default */

    vm_register_builtins(vm);
    return vm;
}

void vm_set_jit(VM* vm, int enabled) {
    if (vm) vm->jit_enabled = enabled;
}

void vm_free(VM* vm) {
    if (!vm) return;
    /* Release any remaining stack values */
    while (vm->sp > 0) {
        val_release(vm_pop(vm));
    }
    /* Tier 3: release pending think-emit value */
    if (vm->think_emit) { val_release(vm->think_emit); vm->think_emit = NULL; }
    /* Release environments */
    if (vm->current_env && vm->current_env != vm->globals) {
        env_release(vm->current_env);
    }
    env_release(vm->globals);
    free(vm);
}

/* =========================================================================
 * vm_register_builtins
 * ====================================================================== */

void vm_register_builtins(VM* vm) {
    register_builtins(vm->globals);
}

/* =========================================================================
 * vm_run — public entry point
 * ====================================================================== */

int vm_run(VM* vm, Chunk* chunk) {
    vm->had_error   = 0;
    vm->error_msg[0] = '\0';

    /* Apply chunk-level `requires` declaration onto the VM's active set.
     * If the program declared `requires` at all, we flip to strict mode
     * (preserving anything granted via `--untrusted`/`--signed` at startup
     * by adding, never widening). */
    if (chunk->has_requires) {
        cap_set_restrict(&vm->caps);
        for (int i = 0; i < chunk->req_cap_count; i++)
            cap_set_grant(&vm->caps, chunk->req_caps[i]);
    }

    Value* ret = NULL;
    int ok = vm_execute(vm, chunk, vm->globals, &ret);
    if (ret) val_release(ret);

    if (ok && !vm->had_error) {
        /* Auto-call main() if defined */
        Value* main_fn = env_get(vm->globals, "main");
        if (main_fn && (main_fn->type == VAL_FUNC || main_fn->type == VAL_NATIVE)) {
            Value* result = vm_call_func(vm, main_fn, NULL, 0, 0);
            if (result) val_release(result);
        }
    }

    if (vm->had_error) {
        fprintf(stderr, "runtime error (line %d): %s\n",
                vm->error_line, vm->error_msg);
        return 0;
    }
    return 1;
}
