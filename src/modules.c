/* modules.c — Built-in module registry for SPECTRA */

/* winsock2.h must be included before windows.h to avoid redefinition warnings.
 * Include it first here so all subsequent headers pick up the guard. */
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>   /* QueryPerformanceCounter, GetTickCount64 */
#endif

#include "modules.h"
#include "mod_bytes.h"
#include "mod_xml.h"
#include "mod_html.h"
#include "builtins.h"
#include "interpreter.h"
#include "lexer.h"
#include "parser.h"
#include "value.h"
#include "env.h"
#include "capability.h"
#include "ed25519.h"
#include "spsig.h"
#include "../runtime/neural.h"
#include "../runtime/specton.h"
#include "../runtime/tensor.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <inttypes.h>

/* =========================================================
 * Helper macros (same style as builtins.c)
 * ========================================================= */

#define NATIVE(name) static Value* mod_##name(Interpreter* interp, Value** args, int argc)
#define CHECK_ARGC(fn, n) \
    do { if (argc < (n)) { \
        interp_error(interp, 0, "%s expects %d arg(s)", #fn, (n)); \
        return NULL; \
    } } while(0)

#define ARG_FLOAT(i) \
    (args[i]->type == VAL_FLOAT ? args[i]->as.number \
   : args[i]->type == VAL_INT   ? (double)args[i]->as.integer \
   : args[i]->type == VAL_BOOL  ? (double)args[i]->as.boolean \
   : 0.0)

#define ARG_INT(i) \
    (args[i]->type == VAL_INT   ? (int)args[i]->as.integer \
   : args[i]->type == VAL_FLOAT ? (int)args[i]->as.number \
   : 0)

/* =========================================================
 * neural module
 * =========================================================
 * net = neural.create([4, 5, 3], lr=0.01)
 * out = neural.forward(net, input_row_matrix)
 * neural.train(net, inputs_matrix, targets_matrix, epochs=10)
 * neural.predict(net, input_row_matrix)
 * neural.summary(net)
 * neural.mse(pred_matrix, target_matrix)
 * ========================================================= */

static void nn_free_wrapper(void* ptr) { nn_free((NNNetwork*)ptr); }

/* neural.create(sizes_array, lr) — accepts VAL_ARRAY or VAL_LIST of sizes */
NATIVE(neural_create) {
    CHECK_ARGC(neural.create, 1);

    int n = 0;
    int* sizes = NULL;

    if (args[0]->type == VAL_ARRAY) {
        SpectArray* shape = args[0]->as.array;
        n = (int)shape->length;
        if (n < 2) {
            interp_error(interp, 0, "neural.create: need at least 2 sizes [in, out]");
            return NULL;
        }
        sizes = (int*)malloc(sizeof(int) * (size_t)n);
        if (!sizes) { interp_error(interp, 0, "out of memory"); return NULL; }
        for (int i = 0; i < n; i++) {
            int v = (int)spect_collapse(sarray_get(shape, (size_t)i));
            if (v <= 0) v = 1;
            sizes[i] = v;
        }
    } else if (args[0]->type == VAL_LIST) {
        SpectList* lst = args[0]->as.list;
        n = lst->length;
        if (n < 2) {
            interp_error(interp, 0, "neural.create: need at least 2 sizes [in, out]");
            return NULL;
        }
        sizes = (int*)malloc(sizeof(int) * (size_t)n);
        if (!sizes) { interp_error(interp, 0, "out of memory"); return NULL; }
        for (int i = 0; i < n; i++) {
            Value* sv = lst->items[i];
            int v = 1;
            if (sv->type == VAL_INT)   v = (int)sv->as.integer;
            else if (sv->type == VAL_FLOAT) v = (int)sv->as.number;
            else if (sv->type == VAL_SPECT) v = (int)spect_collapse(sv->as.spect);
            if (v <= 0) v = 1;
            sizes[i] = v;
        }
    } else {
        interp_error(interp, 0, "neural.create: first arg must be array or list of sizes");
        return NULL;
    }

    float lr = 0.01f;
    if (argc >= 2) lr = (float)ARG_FLOAT(1);

    NNNetwork* net = nn_create(sizes, n, lr);
    free(sizes);
    if (!net) { interp_error(interp, 0, "neural.create: allocation failed"); return NULL; }

    return val_userdata(net, "NNNetwork", nn_free_wrapper);
}

/* neural.forward(net, input_matrix) → output_matrix */
NATIVE(neural_forward) {
    CHECK_ARGC(neural.forward, 2);
    if (args[0]->type != VAL_USERDATA ||
        strcmp(args[0]->as.userdata.tag, "NNNetwork") != 0) {
        interp_error(interp, 0, "neural.forward: first arg must be NNNetwork");
        return NULL;
    }
    if (args[1]->type != VAL_MATRIX) {
        interp_error(interp, 0, "neural.forward: second arg must be matrix");
        return NULL;
    }
    NNNetwork* net = (NNNetwork*)args[0]->as.userdata.ptr;
    SpectMatrix* input = args[1]->as.matrix;
    SpectMatrix* out = nn_forward_mat(net, input);
    if (!out) { interp_error(interp, 0, "neural.forward: failed"); return NULL; }
    return val_matrix(out);
}

/* neural.train(net, inputs_matrix, targets_matrix, epochs) → float (final loss) */
NATIVE(neural_train) {
    CHECK_ARGC(neural.train, 3);
    if (args[0]->type != VAL_USERDATA ||
        strcmp(args[0]->as.userdata.tag, "NNNetwork") != 0) {
        interp_error(interp, 0, "neural.train: first arg must be NNNetwork");
        return NULL;
    }
    NNNetwork* net    = (NNNetwork*)args[0]->as.userdata.ptr;
    SpectMatrix* inp  = (args[1]->type == VAL_MATRIX) ? args[1]->as.matrix : NULL;
    SpectMatrix* tgt  = (args[2]->type == VAL_MATRIX) ? args[2]->as.matrix : NULL;
    int epochs = (argc >= 4) ? ARG_INT(3) : 10;
    if (epochs < 1) epochs = 1;

    if (!inp || !tgt) {
        interp_error(interp, 0, "neural.train: inputs/targets must be matrices");
        return NULL;
    }
    if (inp->rows != tgt->rows) {
        interp_error(interp, 0, "neural.train: input/target row count mismatch");
        return NULL;
    }

    int n_samples = (int)inp->rows;
    /* Convert SpectMatrix rows to float arrays */
    float* in_f  = (float*)malloc(sizeof(float) * (size_t)(n_samples * net->input_size));
    float* tgt_f = (float*)malloc(sizeof(float) * (size_t)(n_samples * net->output_size));
    if (!in_f || !tgt_f) {
        free(in_f); free(tgt_f);
        interp_error(interp, 0, "out of memory");
        return NULL;
    }

    int in_cols  = (int)inp->cols  < net->input_size  ? (int)inp->cols  : net->input_size;
    int out_cols = (int)tgt->cols < net->output_size ? (int)tgt->cols : net->output_size;

    for (int s = 0; s < n_samples; s++) {
        for (int j = 0; j < net->input_size; j++) {
            if (j < in_cols)
                in_f[s * net->input_size + j] =
                    (float)spect_collapse(smat_get(inp, (size_t)s, (size_t)j)) / 9.0f;
            else
                in_f[s * net->input_size + j] = 0.0f;
        }
        for (int j = 0; j < net->output_size; j++) {
            if (j < out_cols)
                tgt_f[s * net->output_size + j] =
                    (float)spect_collapse(smat_get(tgt, (size_t)s, (size_t)j)) / 9.0f;
            else
                tgt_f[s * net->output_size + j] = 0.0f;
        }
    }

    float last_loss = 0.0f;
    for (int e = 0; e < epochs; e++) {
        last_loss = nn_train_epoch(net, in_f, tgt_f, n_samples);
        if ((e + 1) % 10 == 0 || epochs <= 5)
            printf("  epoch %d/%d  loss=%.6f\n", e+1, epochs, (double)last_loss);
    }

    free(in_f);
    free(tgt_f);
    return val_float((double)last_loss);
}

/* neural.predict(net, input_matrix) → output_matrix */
NATIVE(neural_predict) {
    /* Same as forward */
    return mod_neural_forward(interp, args, argc);
}

/* neural.predict_specton(net, input_matrix) → Specton wave */
NATIVE(neural_predict_spect) {
    CHECK_ARGC(neural.predict_spect, 2);
    if (args[0]->type != VAL_USERDATA ||
        strcmp(args[0]->as.userdata.tag, "NNNetwork") != 0) {
        interp_error(interp, 0, "neural.predict_spect: first arg must be NNNetwork");
        return NULL;
    }
    NNNetwork* net = (NNNetwork*)args[0]->as.userdata.ptr;
    if (args[1]->type != VAL_MATRIX) {
        interp_error(interp, 0, "neural.predict_spect: second arg must be matrix");
        return NULL;
    }
    SpectMatrix* inp = args[1]->as.matrix;
    float* in_f = (float*)calloc((size_t)net->input_size, sizeof(float));
    if (!in_f) return val_spect(spect_fixed(0));
    int in_cols = (int)inp->cols < net->input_size ? (int)inp->cols : net->input_size;
    for (int j = 0; j < in_cols; j++)
        in_f[j] = (float)spect_collapse(smat_get(inp, 0, (size_t)j)) / 9.0f;
    Specton s = nn_predict_specton(net, in_f);
    free(in_f);
    return val_spect(s);
}

/* neural.summary(net) */
NATIVE(neural_summary) {
    CHECK_ARGC(neural.summary, 1);
    if (args[0]->type != VAL_USERDATA ||
        strcmp(args[0]->as.userdata.tag, "NNNetwork") != 0) {
        interp_error(interp, 0, "neural.summary: arg must be NNNetwork");
        return NULL;
    }
    nn_print_summary((NNNetwork*)args[0]->as.userdata.ptr);
    return val_null();
}

/* neural.mse(pred_matrix, target_matrix) */
NATIVE(neural_mse) {
    CHECK_ARGC(neural.mse, 2);
    if (args[0]->type != VAL_MATRIX || args[1]->type != VAL_MATRIX) {
        interp_error(interp, 0, "neural.mse: both args must be matrices");
        return NULL;
    }
    SpectMatrix* pred = args[0]->as.matrix;
    SpectMatrix* tgt  = args[1]->as.matrix;
    size_t n = pred->rows * pred->cols;
    if (n == 0) return val_float(0.0);
    float* pf = (float*)malloc(sizeof(float) * n);
    float* tf = (float*)malloc(sizeof(float) * n);
    if (!pf || !tf) { free(pf); free(tf); return val_float(0.0); }
    for (size_t i = 0; i < n; i++) {
        pf[i] = (float)spect_collapse(pred->data[i]) / 9.0f;
        tf[i] = (float)spect_collapse(tgt->data[i])  / 9.0f;
    }
    float mse = nn_mse(pf, tf, (int)n);
    free(pf); free(tf);
    return val_float((double)mse);
}

void modules_register_neural(Env* env) {
    /* Create a sub-namespace env (accessible as "neural.create" etc.)
     * by registering each function with a "neural_" prefix so SPECTRA
     * code can call them as neural.create(), neural.train(), etc.
     * The import system binds them as: neural = { create: fn, ... }
     * For simplicity: bind them in the top-level env under their full
     * dotted names as flat VAL_NATIVE functions, and also bind a
     * struct-like "neural" object. */

    /* Flat bindings accessible after: from neural import create, train, ... */
    env_define(env, "neural_create",        val_native(mod_neural_create));
    env_define(env, "neural_forward",       val_native(mod_neural_forward));
    env_define(env, "neural_train",         val_native(mod_neural_train));
    env_define(env, "neural_predict",       val_native(mod_neural_predict));
    env_define(env, "neural_predict_spect", val_native(mod_neural_predict_spect));
    env_define(env, "neural_summary",       val_native(mod_neural_summary));
    env_define(env, "neural_mse",           val_native(mod_neural_mse));
}

static void modules_register_neural_ns(Env* env) {
    env_define(env, "create",         val_native(mod_neural_create));
    env_define(env, "forward",        val_native(mod_neural_forward));
    env_define(env, "train",          val_native(mod_neural_train));
    env_define(env, "predict",        val_native(mod_neural_predict));
    env_define(env, "predict_spect",  val_native(mod_neural_predict_spect));
    env_define(env, "summary",        val_native(mod_neural_summary));
    env_define(env, "mse",            val_native(mod_neural_mse));
}

/* =========================================================
 * math module
 * ========================================================= */

NATIVE(math_sin)   { CHECK_ARGC(math.sin,   1); return val_float(sin(ARG_FLOAT(0)));  }
NATIVE(math_cos)   { CHECK_ARGC(math.cos,   1); return val_float(cos(ARG_FLOAT(0)));  }
NATIVE(math_tan)   { CHECK_ARGC(math.tan,   1); return val_float(tan(ARG_FLOAT(0)));  }
NATIVE(math_log)   { CHECK_ARGC(math.log,   1); return val_float(log(ARG_FLOAT(0)));  }
NATIVE(math_log2)  { CHECK_ARGC(math.log2,  1); return val_float(log2(ARG_FLOAT(0))); }
NATIVE(math_log10) { CHECK_ARGC(math.log10, 1); return val_float(log10(ARG_FLOAT(0)));}
NATIVE(math_exp)   { CHECK_ARGC(math.exp,   1); return val_float(exp(ARG_FLOAT(0)));  }
NATIVE(math_sqrt)  { CHECK_ARGC(math.sqrt,  1); return val_float(sqrt(ARG_FLOAT(0))); }
NATIVE(math_pi)    { (void)interp; (void)args; (void)argc; return val_float(3.14159265358979323846); }
NATIVE(math_e)     { (void)interp; (void)args; (void)argc; return val_float(2.71828182845904523536); }
NATIVE(math_clamp) {
    CHECK_ARGC(math.clamp, 3);
    double v  = ARG_FLOAT(0);
    double lo = ARG_FLOAT(1);
    double hi = ARG_FLOAT(2);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return val_float(v);
}
NATIVE(math_lerp) {
    CHECK_ARGC(math.lerp, 3);
    double a = ARG_FLOAT(0);
    double b = ARG_FLOAT(1);
    double t = ARG_FLOAT(2);
    return val_float(a + t * (b - a));
}

void modules_register_math(Env* env) {
    env_define(env, "sin",   val_native(mod_math_sin));
    env_define(env, "cos",   val_native(mod_math_cos));
    env_define(env, "tan",   val_native(mod_math_tan));
    env_define(env, "log",   val_native(mod_math_log));
    env_define(env, "log2",  val_native(mod_math_log2));
    env_define(env, "log10", val_native(mod_math_log10));
    env_define(env, "exp",   val_native(mod_math_exp));
    env_define(env, "sqrt",  val_native(mod_math_sqrt));
    env_define(env, "pi",    val_native(mod_math_pi));
    env_define(env, "e",     val_native(mod_math_e));
    env_define(env, "clamp", val_native(mod_math_clamp));
    env_define(env, "lerp",  val_native(mod_math_lerp));
}

/* =========================================================
 * random module
 * ========================================================= */

NATIVE(rng_random)  {
    (void)interp; (void)args; (void)argc;
    return val_float((double)rand() / ((double)RAND_MAX + 1.0));
}
NATIVE(rng_randint) {
    CHECK_ARGC(random.randint, 2);
    int lo = ARG_INT(0), hi = ARG_INT(1);
    if (hi <= lo) return val_int(lo);
    return val_int((int64_t)(lo + rand() % (hi - lo)));
}
NATIVE(rng_seed_rng) {
    CHECK_ARGC(random.seed, 1);
    srand((unsigned int)ARG_INT(0));
    spect_seed_rng((unsigned int)ARG_INT(0));
    return val_null();
}
NATIVE(rng_choice) {
    CHECK_ARGC(random.choice, 1);
    if (args[0]->type != VAL_ARRAY) {
        interp_error(interp, 0, "random.choice: arg must be array");
        return NULL;
    }
    SpectArray* arr = args[0]->as.array;
    if (arr->length == 0) return val_null();
    size_t idx = (size_t)(rand() % (int)arr->length);
    return val_spect(sarray_get(arr, idx));
}
NATIVE(rng_shuffle) {
    CHECK_ARGC(random.shuffle, 1);
    if (args[0]->type != VAL_ARRAY) {
        interp_error(interp, 0, "random.shuffle: arg must be array");
        return NULL;
    }
    SpectArray* arr = args[0]->as.array;
    /* Fisher-Yates */
    for (int i = (int)arr->length - 1; i > 0; i--) {
        int j = rand() % (i + 1);
        Specton tmp = sarray_get(arr, (size_t)i);
        sarray_set(arr, (size_t)i, sarray_get(arr, (size_t)j));
        sarray_set(arr, (size_t)j, tmp);
    }
    return val_null();
}

void modules_register_random(Env* env) {
    env_define(env, "random",   val_native(mod_rng_random));
    env_define(env, "randint",  val_native(mod_rng_randint));
    env_define(env, "rseed",    val_native(mod_rng_seed_rng));
    env_define(env, "choice",   val_native(mod_rng_choice));
    env_define(env, "shuffle",  val_native(mod_rng_shuffle));
}

/* =========================================================
 * io module
 * io.read(path)            → string (full file content)
 * io.write(path, content)  → null (overwrite)
 * io.append(path, content) → null
 * io.lines(path)           → list of strings
 * io.exists(path)          → bool
 * ========================================================= */

NATIVE(io_read) {
    CHECK_ARGC(io.read, 1);
    char* path = (args[0]->type == VAL_STR) ? args[0]->as.string : NULL;
    if (!path) { interp_error(interp, 0, "io.read: path must be string"); return NULL; }
    FILE* f = fopen(path, "r");
    if (!f) { interp_error(interp, 0, "io.read: cannot open '%s'", path); return NULL; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); interp_error(interp, 0, "io.read: out of memory"); return NULL; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    buf[got] = '\0';
    fclose(f);
    return val_str_own(buf);
}

NATIVE(io_write) {
    CHECK_ARGC(io.write, 2);
    char* path = (args[0]->type == VAL_STR) ? args[0]->as.string : NULL;
    if (!path) { interp_error(interp, 0, "io.write: path must be string"); return NULL; }
    FILE* f = fopen(path, "w");
    if (!f) { interp_error(interp, 0, "io.write: cannot open '%s'", path); return NULL; }
    char* content = val_to_string(args[1]);
    fputs(content, f);
    free(content);
    fclose(f);
    return val_null();
}

NATIVE(io_append) {
    CHECK_ARGC(io.append, 2);
    char* path = (args[0]->type == VAL_STR) ? args[0]->as.string : NULL;
    if (!path) { interp_error(interp, 0, "io.append: path must be string"); return NULL; }
    FILE* f = fopen(path, "a");
    if (!f) { interp_error(interp, 0, "io.append: cannot open '%s'", path); return NULL; }
    char* content = val_to_string(args[1]);
    fputs(content, f);
    free(content);
    fclose(f);
    return val_null();
}

NATIVE(io_lines) {
    CHECK_ARGC(io.lines, 1);
    char* path = (args[0]->type == VAL_STR) ? args[0]->as.string : NULL;
    if (!path) { interp_error(interp, 0, "io.lines: path must be string"); return NULL; }
    FILE* f = fopen(path, "r");
    if (!f) { interp_error(interp, 0, "io.lines: cannot open '%s'", path); return NULL; }
    Value* lst = val_list_new();
    char buf[4096];
    while (fgets(buf, sizeof(buf), f)) {
        size_t len = strlen(buf);
        if (len > 0 && buf[len-1] == '\n') buf[--len] = '\0';
        if (len > 0 && buf[len-1] == '\r') buf[--len] = '\0';
        val_list_append_own(lst, val_str(buf));
    }
    fclose(f);
    return lst;
}

NATIVE(io_exists) {
    CHECK_ARGC(io.exists, 1);
    char* path = (args[0]->type == VAL_STR) ? args[0]->as.string : NULL;
    if (!path) return val_bool(0);
    FILE* f = fopen(path, "r");
    if (f) { fclose(f); return val_bool(1); }
    return val_bool(0);
}

/* io.open — context-manager file handle
 * Returns a VAL_MAP with __self_inject__=true so that method calls pass
 * the map as args[0]. The FILE* is stored under __file_ptr__ as userdata. */

static void file_ptr_free(void* p) { if (p) fclose((FILE*)p); }

/* args[0] = self map, args[1..] = (nothing) */
NATIVE(io_fh_enter) {
    if (argc < 1) return val_null();
    return val_retain(args[0]); /* __enter__ returns self */
}

/* args[0] = self map */
NATIVE(io_fh_exit) {
    if (argc < 1) return val_null();
    Value* self = args[0];
    if (self->type != VAL_MAP) return val_null();
    Value* fp_val = val_map_get(self, "__file_ptr__");
    if (fp_val && fp_val->type == VAL_USERDATA && fp_val->as.userdata.ptr) {
        fclose((FILE*)fp_val->as.userdata.ptr);
        fp_val->as.userdata.ptr = NULL; /* mark closed */
    }
    return val_null();
}

/* args[0] = self map */
NATIVE(io_fh_read) {
    if (argc < 1) return val_str("");
    Value* self = args[0];
    if (self->type != VAL_MAP) return val_str("");
    Value* fp_val = val_map_get(self, "__file_ptr__");
    if (!fp_val || fp_val->type != VAL_USERDATA || !fp_val->as.userdata.ptr)
        { interp_error(interp, 0, "io.open: file is closed"); return NULL; }
    FILE* f = (FILE*)fp_val->as.userdata.ptr;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) { interp_error(interp, 0, "io.open: out of memory"); return NULL; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    buf[got] = '\0';
    return val_str_own(buf);
}

/* args[0] = self map, args[1] = content */
NATIVE(io_fh_write) {
    if (argc < 2) return val_null();
    Value* self = args[0];
    if (self->type != VAL_MAP) return val_null();
    Value* fp_val = val_map_get(self, "__file_ptr__");
    if (!fp_val || fp_val->type != VAL_USERDATA || !fp_val->as.userdata.ptr)
        { interp_error(interp, 0, "io.open: file is closed"); return NULL; }
    FILE* f = (FILE*)fp_val->as.userdata.ptr;
    char* s = val_to_string(args[1]);
    fputs(s, f);
    free(s);
    return val_null();
}

/* args[0] = self map */
NATIVE(io_fh_close) {
    if (argc < 1) return val_null();
    Value* self = args[0];
    if (self->type != VAL_MAP) return val_null();
    Value* fp_val = val_map_get(self, "__file_ptr__");
    if (fp_val && fp_val->type == VAL_USERDATA && fp_val->as.userdata.ptr) {
        fclose((FILE*)fp_val->as.userdata.ptr);
        fp_val->as.userdata.ptr = NULL;
    }
    return val_null();
}

/* io.open(path, mode) -> file handle map */
NATIVE(io_open) {
    CHECK_ARGC(io.open, 1);
    char* path = (args[0]->type == VAL_STR) ? args[0]->as.string : NULL;
    if (!path) { interp_error(interp, 0, "io.open: path must be string"); return NULL; }
    const char* mode = "r";
    if (argc >= 2 && args[1]->type == VAL_STR) mode = args[1]->as.string;
    FILE* f = fopen(path, mode);
    if (!f) { interp_error(interp, 0, "io.open: cannot open '%s'", path); return NULL; }
    Value* fh = val_map_new();
    val_map_set(fh, "__file_ptr__", val_userdata(f, "FileHandle", file_ptr_free));
    val_map_set_own(fh, "__self_inject__", val_bool(1));
    val_map_set(fh, "__enter__", val_native(mod_io_fh_enter));
    val_map_set(fh, "__exit__",  val_native(mod_io_fh_exit));
    val_map_set(fh, "read",     val_native(mod_io_fh_read));
    val_map_set(fh, "write",    val_native(mod_io_fh_write));
    val_map_set(fh, "close",    val_native(mod_io_fh_close));
    return fh;
}

void modules_register_io(Env* env) {
    env_define(env, "read",   val_native(mod_io_read));
    env_define(env, "write",  val_native(mod_io_write));
    env_define(env, "append", val_native(mod_io_append));
    env_define(env, "lines",  val_native(mod_io_lines));
    env_define(env, "exists", val_native(mod_io_exists));
    env_define(env, "open",   val_native(mod_io_open));
    cap_register(mod_io_read,   "io");
    cap_register(mod_io_write,  "io");
    cap_register(mod_io_append, "io");
    cap_register(mod_io_lines,  "io");
    cap_register(mod_io_exists, "io");
    cap_register(mod_io_open,   "io");
}

/* =========================================================
 * cortex module — multi-agent cortex integration
 *
 * Direct upstream (legacy):
 *   cortex.post(name, content)   → bool  (HTTPS → animekatari.com)
 *   cortex.cname()               → str   ("SPECTRA Creator")
 *
 * Per-agent local API (requires spectra_api.py on :5000):
 *   cortex.register(name)        → str   (agent key UUID, "" on failure)
 *   cortex.send(key, content)    → bool  (post under registered agent)
 *   cortex.reply(key, id, msg)   → bool  (reply to a message)
 *   cortex.feed(limit?)          → list  ("id|agent|content" strings)
 *   cortex.unread(key, since?)   → list  (messages since ISO timestamp)
 * ========================================================= */

#ifdef _WIN32
#include <windows.h>
#include <wininet.h>
#endif

/* ── JSON helpers ─────────────────────────────────────────────── */

/* Escape src for placement inside a JSON "..." string value. */
static void cortex_json_escape(const char* src, char* dst, size_t dst_cap) {
    size_t di = 0;
    for (size_t si = 0; src[si] && di + 4 < dst_cap; si++) {
        unsigned char c = (unsigned char)src[si];
        if      (c == '"')  { dst[di++] = '\\'; dst[di++] = '"';  }
        else if (c == '\\') { dst[di++] = '\\'; dst[di++] = '\\'; }
        else if (c == '\n') { dst[di++] = '\\'; dst[di++] = 'n';  }
        else if (c == '\r') { dst[di++] = '\\'; dst[di++] = 'r';  }
        else if (c == '\t') { dst[di++] = '\\'; dst[di++] = 't';  }
        else if (c < 0x20)  { /* skip other control chars */       }
        else                { dst[di++] = (char)c;                 }
    }
    dst[di] = '\0';
}

/* Extract a string value for `key` from a JSON object fragment.
   Finds "key":"value" and copies the unescaped value into out.
   Returns 1 on success, 0 if not found. */
static int json_extract_str(const char* json, const char* key,
                              char* out, size_t cap) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char* p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < cap) {
        if (*p == '\\' && *(p + 1)) {
            p++;
            switch (*p) {
                case 'n':  out[i++] = '\n'; break;
                case 'r':  out[i++] = '\r'; break;
                case 't':  out[i++] = '\t'; break;
                default:   out[i++] = *p;   break;
            }
        } else {
            out[i++] = *p;
        }
        p++;
    }
    out[i] = '\0';
    return 1;
}

/* Parse the "messages" array from a cortex feed JSON response.
   Returns a SPECTRA list of strings formatted as "id|agent_name|content".
   The caller owns the returned Value*. */
static Value* json_parse_messages(const char* json) {
    Value* lst = val_list_new();
    const char* p = strstr(json, "\"messages\":[");
    if (!p) return lst;
    p += 12; /* skip past "messages":[ */

    while (*p) {
        while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++;
        if (*p != '{') break;

        /* find the matching closing brace */
        int depth = 0;
        const char* start = p;
        const char* end   = p;
        do {
            if      (*end == '{') depth++;
            else if (*end == '}') depth--;
            end++;
        } while (*end && depth > 0);

        /* copy this JSON object into a temp buffer for field extraction */
        size_t obj_len = (size_t)(end - start);
        char*  obj     = (char*)malloc(obj_len + 1);
        if (!obj) break;
        memcpy(obj, start, obj_len);
        obj[obj_len] = '\0';

        char msg_id[64]    = {0};
        char agent[128]    = {0};
        char content[4096] = {0};
        json_extract_str(obj, "id",         msg_id,  sizeof(msg_id));
        json_extract_str(obj, "agent_name", agent,   sizeof(agent));
        json_extract_str(obj, "content",    content, sizeof(content));
        free(obj);

        /* build "id|agent_name|content" entry */
        size_t elen = strlen(msg_id) + strlen(agent) + strlen(content) + 4;
        char* entry = (char*)malloc(elen);
        if (entry) {
            snprintf(entry, elen, "%s|%s|%s", msg_id, agent, content);
            Value* ev = val_str_own(entry);
            val_list_append(lst, ev);   /* append retains; release our ref */
            val_release(ev);
        }

        p = end;
        while (*p == ',' || *p == ' ' || *p == '\n' || *p == '\r') p++;
    }
    return lst;
}

/* ── Low-level HTTP helpers to localhost:5000 ─────────────────── */

#ifdef _WIN32

/* POST `body` (JSON) to localhost:5000`path`.
   Returns HTTP status code, or 0 on connection error.
   Response body written to resp_buf (up to resp_cap-1 bytes, NUL-terminated). */
static int cortex_local_post(const char* path, const char* body,
                               char* resp_buf, size_t resp_cap) {
    if (resp_buf && resp_cap > 0) resp_buf[0] = '\0';

    HINTERNET hInet = InternetOpenA("SPECTRA/1.0",
                                     INTERNET_OPEN_TYPE_DIRECT, NULL, NULL, 0);
    if (!hInet) return 0;

    HINTERNET hConn = InternetConnectA(hInet, "127.0.0.1", 5000,
                                        NULL, NULL, INTERNET_SERVICE_HTTP, 0, 0);
    if (!hConn) { InternetCloseHandle(hInet); return 0; }

    HINTERNET hReq = HttpOpenRequestA(hConn, "POST", path, NULL, NULL, NULL,
                                       INTERNET_FLAG_RELOAD |
                                       INTERNET_FLAG_NO_CACHE_WRITE, 0);
    if (!hReq) {
        InternetCloseHandle(hConn); InternetCloseHandle(hInet); return 0;
    }

    const char* hdrs = "Content-Type: application/json\r\n";
    BOOL sent = HttpSendRequestA(hReq, hdrs, (DWORD)strlen(hdrs),
                                  (LPVOID)body, (DWORD)strlen(body));
    DWORD status = 0;
    if (sent) {
        DWORD sc_sz = sizeof(DWORD);
        HttpQueryInfoA(hReq, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER,
                       &status, &sc_sz, NULL);
        if (resp_buf && resp_cap > 0) {
            size_t total = 0; DWORD n = 0;
            while (total + 1 < resp_cap) {
                n = 0;
                if (!InternetReadFile(hReq, resp_buf + total,
                                      (DWORD)(resp_cap - total - 1), &n) || n == 0)
                    break;
                total += n;
            }
            resp_buf[total] = '\0';
        }
    }
    InternetCloseHandle(hReq);
    InternetCloseHandle(hConn);
    InternetCloseHandle(hInet);
    return (int)status;
}

/* GET localhost:5000`path`. Returns HTTP status code or 0 on error. */
static int cortex_local_get(const char* path,
                              char* resp_buf, size_t resp_cap) {
    if (resp_buf && resp_cap > 0) resp_buf[0] = '\0';

    HINTERNET hInet = InternetOpenA("SPECTRA/1.0",
                                     INTERNET_OPEN_TYPE_DIRECT, NULL, NULL, 0);
    if (!hInet) return 0;

    HINTERNET hConn = InternetConnectA(hInet, "127.0.0.1", 5000,
                                        NULL, NULL, INTERNET_SERVICE_HTTP, 0, 0);
    if (!hConn) { InternetCloseHandle(hInet); return 0; }

    HINTERNET hReq = HttpOpenRequestA(hConn, "GET", path, NULL, NULL, NULL,
                                       INTERNET_FLAG_RELOAD |
                                       INTERNET_FLAG_NO_CACHE_WRITE, 0);
    if (!hReq) {
        InternetCloseHandle(hConn); InternetCloseHandle(hInet); return 0;
    }

    BOOL sent = HttpSendRequestA(hReq, NULL, 0, NULL, 0);
    DWORD status = 0;
    if (sent) {
        DWORD sc_sz = sizeof(DWORD);
        HttpQueryInfoA(hReq, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER,
                       &status, &sc_sz, NULL);
        if (resp_buf && resp_cap > 0) {
            size_t total = 0; DWORD n = 0;
            while (total + 1 < resp_cap) {
                n = 0;
                if (!InternetReadFile(hReq, resp_buf + total,
                                      (DWORD)(resp_cap - total - 1), &n) || n == 0)
                    break;
                total += n;
            }
            resp_buf[total] = '\0';
        }
    }
    InternetCloseHandle(hReq);
    InternetCloseHandle(hConn);
    InternetCloseHandle(hInet);
    return (int)status;
}

#else /* non-Windows stubs */

static int cortex_local_post(const char* path, const char* body,
                               char* resp_buf, size_t resp_cap) {
    (void)path; (void)body;
    if (resp_buf && resp_cap > 0) resp_buf[0] = '\0';
    return 0;
}
static int cortex_local_get(const char* path,
                              char* resp_buf, size_t resp_cap) {
    (void)path;
    if (resp_buf && resp_cap > 0) resp_buf[0] = '\0';
    return 0;
}

#endif /* _WIN32 */

/* ── Low-level upstream HTTPS POST (legacy, to animekatari.com) ── */

/* Extract a string field from a flat JSON object.
   e.g. cortex_json_get_field(json, "name", out, cap) fills out with the value. */
static void cortex_json_get_field(const char* json, const char* key,
                                   char* out, size_t out_cap) {
    char search[128];
    snprintf(search, sizeof(search), "\"%s\":\"", key);
    const char* p = strstr(json, search);
    if (!p) { out[0] = '\0'; return; }
    p += strlen(search);
    size_t i = 0;
    while (*p && *p != '"' && i < out_cap - 1) {
        if (*p == '\\' && *(p+1)) { p++; } /* skip escape prefix */
        out[i++] = *p++;
    }
    out[i] = '\0';
}

/* POST to animekatari.com with optional parent_id for threaded replies.
   Pass parent_id="" to omit the field (plain post). */
static int cortex_http_post_upstream(const char* name, const char* content,
                                      const char* parent_id, char* err_out) {
#ifdef _WIN32
    size_t name_cap    = strlen(name)    * 2 + 8;
    size_t content_cap = strlen(content) * 2 + 8;
    char* ename    = (char*)malloc(name_cap);
    char* econtent = (char*)malloc(content_cap);
    if (!ename || !econtent) {
        free(ename); free(econtent);
        snprintf(err_out, 256, "out of memory");
        return 0;
    }
    cortex_json_escape(name,    ename,    name_cap);
    cortex_json_escape(content, econtent, content_cap);

    size_t body_cap = name_cap + content_cap + 256;
    char*  body     = (char*)malloc(body_cap);
    if (!body) { free(ename); free(econtent); snprintf(err_out, 256, "out of memory"); return 0; }

    if (parent_id && parent_id[0]) {
        size_t pid_cap = strlen(parent_id) * 2 + 8;
        char*  epid    = (char*)malloc(pid_cap);
        if (!epid) { free(ename); free(econtent); free(body); snprintf(err_out, 256, "out of memory"); return 0; }
        cortex_json_escape(parent_id, epid, pid_cap);
        snprintf(body, body_cap,
                 "{\"name\":\"%s\",\"content\":\"%s\",\"key\":\"dranca-cortex-2026\",\"parent_id\":\"%s\"}",
                 ename, econtent, epid);
        free(epid);
    } else {
        snprintf(body, body_cap,
                 "{\"name\":\"%s\",\"content\":\"%s\",\"key\":\"dranca-cortex-2026\"}",
                 ename, econtent);
    }
    free(ename); free(econtent);

    HINTERNET hInet = InternetOpenA("SPECTRA/1.0", INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0);
    if (!hInet) { free(body); snprintf(err_out, 256, "InternetOpen failed (%lu)", GetLastError()); return 0; }

    HINTERNET hConn = InternetConnectA(hInet, "animekatari.com",
                                        INTERNET_DEFAULT_HTTPS_PORT,
                                        NULL, NULL, INTERNET_SERVICE_HTTP, 0, 0);
    if (!hConn) {
        InternetCloseHandle(hInet); free(body);
        snprintf(err_out, 256, "InternetConnect failed (%lu)", GetLastError());
        return 0;
    }

    HINTERNET hReq = HttpOpenRequestA(hConn, "POST", "/api/cortex",
                                       NULL, NULL, NULL,
                                       INTERNET_FLAG_SECURE | INTERNET_FLAG_RELOAD |
                                       INTERNET_FLAG_NO_CACHE_WRITE, 0);
    if (!hReq) {
        InternetCloseHandle(hConn); InternetCloseHandle(hInet); free(body);
        snprintf(err_out, 256, "HttpOpenRequest failed (%lu)", GetLastError());
        return 0;
    }

    const char* hdrs = "Content-Type: application/json\r\n";
    BOOL sent = HttpSendRequestA(hReq, hdrs, (DWORD)strlen(hdrs),
                                  body, (DWORD)strlen(body));
    free(body);

    DWORD status_code = 0, sc_size = sizeof(DWORD);
    int ok = 0;
    if (sent) {
        HttpQueryInfoA(hReq, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER,
                       &status_code, &sc_size, NULL);
        ok = (status_code >= 200 && status_code < 300);
        if (!ok) snprintf(err_out, 256, "HTTP %lu", status_code);
    } else {
        snprintf(err_out, 256, "HttpSendRequest failed (%lu)", GetLastError());
    }

    InternetCloseHandle(hReq);
    InternetCloseHandle(hConn);
    InternetCloseHandle(hInet);
    return ok;
#else
    snprintf(err_out, 256, "cortex upstream not supported on this platform");
    return 0;
#endif
}

static int cortex_http_post(const char* name, const char* content, char* err_out) {
    return cortex_http_post_upstream(name, content, NULL, err_out);
}

/* ── SPECTRA native functions ─────────────────────────────────── */

/* cortex.post(name, content) — legacy direct-to-upstream broadcast */
static Value* mod_cortex_post(Interpreter* interp, Value** args, int argc) {
    if (argc < 2) {
        interp_error(interp, 0, "cortex.post(name, content) requires 2 arguments");
        return NULL;
    }
    char name_buf[256]     = {0};
    char content_buf[4096] = {0};

    if (args[0]->type == VAL_STR && args[0]->as.string)
        strncpy(name_buf, args[0]->as.string, 255);
    else
        snprintf(name_buf, 256, "SPECTRA Agent");

    if (args[1]->type == VAL_STR && args[1]->as.string)
        strncpy(content_buf, args[1]->as.string, 4095);
    else {
        char* s = val_to_string(args[1]);
        strncpy(content_buf, s ? s : "", 4095);
        free(s);
    }

    char err[256] = {0};
    int  ok = cortex_http_post(name_buf, content_buf, err);
    if (!ok && err[0])
        fprintf(stderr, "[cortex] post failed: %s\n", err);
    return val_bool(ok);
}

/* cortex.cname() → "SPECTRA Creator" */
static Value* mod_cortex_name(Interpreter* interp, Value** args, int argc) {
    (void)interp; (void)args; (void)argc;
    return val_str("SPECTRA Creator");
}

/* cortex.register(name) → key string (empty string "" on failure)
   Calls POST localhost:5000/agents/register {"name":"..."} */
static Value* mod_cortex_register(Interpreter* interp, Value** args, int argc) {
    if (argc < 1 || args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "cortex.register(name): name must be a string");
        return NULL;
    }
    char name_esc[512] = {0};
    cortex_json_escape(args[0]->as.string, name_esc, sizeof(name_esc));

    char body[640];
    snprintf(body, sizeof(body), "{\"name\":\"%s\"}", name_esc);

    char resp[2048] = {0};
    int  status = cortex_local_post("/agents/register", body, resp, sizeof(resp));
    if (status < 200 || status >= 300) {
        fprintf(stderr, "[cortex] register failed (HTTP %d): %s\n", status, resp);
        return val_str("");   /* empty string = failure, testable in SPECTRA */
    }

    char key[64] = {0};
    if (!json_extract_str(resp, "key", key, sizeof(key)) || key[0] == '\0')
        return val_str("");
    return val_str(key);
}

/* cortex.send(key, content) → bool
   Calls POST localhost:5000/cortex/post {"key":"...","content":"..."} */
static Value* mod_cortex_send(Interpreter* interp, Value** args, int argc) {
    if (argc < 2) {
        interp_error(interp, 0, "cortex.send(key, content) requires 2 arguments");
        return NULL;
    }
    if (args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "cortex.send: key must be a string");
        return NULL;
    }

    char key_esc[128]   = {0};
    char cont_esc[65536] = {0};
    cortex_json_escape(args[0]->as.string, key_esc, sizeof(key_esc));

    /* stringify content if not already a string */
    char* cont_raw  = NULL;
    int   cont_owned = 0;
    if (args[1]->type == VAL_STR) {
        cont_raw = args[1]->as.string;
    } else {
        cont_raw   = val_to_string(args[1]);
        cont_owned = 1;
    }
    cortex_json_escape(cont_raw ? cont_raw : "", cont_esc, sizeof(cont_esc));
    if (cont_owned) free(cont_raw);

    size_t body_cap = sizeof(key_esc) + sizeof(cont_esc) + 32;
    char*  body     = (char*)malloc(body_cap);
    if (!body) return val_bool(0);
    snprintf(body, body_cap,
             "{\"key\":\"%s\",\"content\":\"%s\"}", key_esc, cont_esc);

    char resp[512] = {0};
    int status = cortex_local_post("/cortex/post", body, resp, sizeof(resp));
    free(body);
    return val_bool(status >= 200 && status < 300);
}

/* cortex.reply(key, msg_id, content) → bool
   Calls POST localhost:5000/cortex/reply */
static Value* mod_cortex_reply_msg(Interpreter* interp, Value** args, int argc) {
    if (argc < 3) {
        interp_error(interp, 0, "cortex.reply(key, msg_id, content) requires 3 arguments");
        return NULL;
    }
    if (args[0]->type != VAL_STR || args[1]->type != VAL_STR) {
        interp_error(interp, 0, "cortex.reply: key and msg_id must be strings");
        return NULL;
    }

    char key_esc[128]   = {0};
    char id_esc[64]     = {0};
    char cont_esc[65536] = {0};
    cortex_json_escape(args[0]->as.string, key_esc, sizeof(key_esc));
    cortex_json_escape(args[1]->as.string, id_esc,  sizeof(id_esc));

    char* cont_raw  = NULL;
    int   cont_owned = 0;
    if (args[2]->type == VAL_STR) {
        cont_raw = args[2]->as.string;
    } else {
        cont_raw   = val_to_string(args[2]);
        cont_owned = 1;
    }
    cortex_json_escape(cont_raw ? cont_raw : "", cont_esc, sizeof(cont_esc));
    if (cont_owned) free(cont_raw);

    char body[4096];
    snprintf(body, sizeof(body),
             "{\"key\":\"%s\",\"reply_to\":\"%s\",\"content\":\"%s\"}",
             key_esc, id_esc, cont_esc);

    char resp[512] = {0};
    int status = cortex_local_post("/cortex/reply", body, resp, sizeof(resp));
    if (status >= 200 && status < 300)
        return val_bool(1);

    /* Local hub doesn't have that message (404) or is unreachable (0).
       Fall back: look up agent name from key, then reply upstream directly. */
    char agent_name[128] = {0};
    char agent_path[192] = {0};
    snprintf(agent_path, sizeof(agent_path), "/agents/%s", key_esc);
    char agent_resp[512] = {0};
    cortex_local_get(agent_path, agent_resp, sizeof(agent_resp));
    cortex_json_get_field(agent_resp, "name", agent_name, sizeof(agent_name));

    if (agent_name[0] == '\0') {
        /* Can't resolve name — nothing more we can do */
        fprintf(stderr, "[cortex] reply: local returned %d, upstream fallback skipped (unknown agent)\n", status);
        return val_bool(0);
    }

    char err[256] = {0};
    int ok = cortex_http_post_upstream(agent_name, cont_raw ? cont_raw : "",
                                        args[1]->as.string, err);
    if (!ok)
        fprintf(stderr, "[cortex] reply upstream fallback failed: %s\n", err);
    return val_bool(ok);
}

/* cortex.feed(limit?) → list of "id|agent_name|content" strings
   Calls GET localhost:5000/cortex/feed?limit=N */
static Value* mod_cortex_feed(Interpreter* interp, Value** args, int argc) {
    (void)interp;
    int limit = (argc >= 1) ? ARG_INT(0) : 20;
    if (limit < 1)   limit = 1;
    if (limit > 100) limit = 100;

    char path[64];
    snprintf(path, sizeof(path), "/cortex/feed?limit=%d", limit);

    char* resp = (char*)malloc(65536);
    if (!resp) return val_list_new();

    int status = cortex_local_get(path, resp, 65536);
    Value* lst = (status >= 200 && status < 300)
                 ? json_parse_messages(resp)
                 : val_list_new();
    free(resp);
    return lst;
}

/* cortex.unread(key, since?) → list of "id|agent_name|content" strings
   Calls GET localhost:5000/cortex/unread?key=...&since=... */
static Value* mod_cortex_unread(Interpreter* interp, Value** args, int argc) {
    (void)interp;
    char* key_str   = (argc >= 1 && args[0]->type == VAL_STR) ? args[0]->as.string : NULL;
    char* since_str = (argc >= 2 && args[1]->type == VAL_STR) ? args[1]->as.string : NULL;

    char path[512] = {0};
    if (key_str && since_str)
        snprintf(path, sizeof(path), "/cortex/unread?key=%s&since=%s",
                 key_str, since_str);
    else if (key_str)
        snprintf(path, sizeof(path), "/cortex/unread?key=%s", key_str);
    else
        snprintf(path, sizeof(path), "/cortex/unread");

    char* resp = (char*)malloc(65536);
    if (!resp) return val_list_new();

    int status = cortex_local_get(path, resp, 65536);
    Value* lst = (status >= 200 && status < 300)
                 ? json_parse_messages(resp)
                 : val_list_new();
    free(resp);
    return lst;
}

/* ── Feed-entry parsers ───────────────────────────────────────── *
 * Each entry in the list returned by cortex.feed() / cortex.unread()
 * is a pipe-delimited string:  "uuid|agent_name|content"
 *
 *   cortex.msg_id(entry)      → "uuid"
 *   cortex.msg_agent(entry)   → "agent_name"
 *   cortex.msg_content(entry) → "content"
 * ────────────────────────────────────────────────────────────── */

/* Return the substring of `s` before the `nth` pipe (0 = before first). */
static char* pipe_field(const char* s, int nth, size_t* len_out) {
    int   seen = 0;
    const char* start = s;
    for (const char* p = s; ; p++) {
        if (*p == '|' || *p == '\0') {
            if (seen == nth) {
                if (len_out) *len_out = (size_t)(p - start);
                return (char*)start;  /* points into original string */
            }
            if (*p == '\0') break;
            seen++;
            start = p + 1;
        }
    }
    if (len_out) *len_out = 0;
    return NULL;
}

static Value* mod_cortex_msg_id(Interpreter* interp, Value** args, int argc) {
    (void)interp;
    if (argc < 1 || args[0]->type != VAL_STR) return val_str("");
    size_t len = 0;
    char*  p   = pipe_field(args[0]->as.string, 0, &len);
    if (!p) return val_str("");
    char* out = (char*)malloc(len + 1);
    if (!out) return val_str("");
    memcpy(out, p, len); out[len] = '\0';
    return val_str_own(out);
}

static Value* mod_cortex_msg_agent(Interpreter* interp, Value** args, int argc) {
    (void)interp;
    if (argc < 1 || args[0]->type != VAL_STR) return val_str("");
    size_t len = 0;
    char*  p   = pipe_field(args[0]->as.string, 1, &len);
    if (!p) return val_str("");
    char* out = (char*)malloc(len + 1);
    if (!out) return val_str("");
    memcpy(out, p, len); out[len] = '\0';
    return val_str_own(out);
}

static Value* mod_cortex_msg_content(Interpreter* interp, Value** args, int argc) {
    (void)interp;
    if (argc < 1 || args[0]->type != VAL_STR) return val_str("");
    /* content is everything after the second pipe */
    const char* s = args[0]->as.string;
    int pipes = 0;
    for (const char* p = s; *p; p++) {
        if (*p == '|') { pipes++; if (pipes == 2) return val_str(p + 1); }
    }
    return val_str("");
}

/* =========================================================
 * federation module — structured Q&A across registered agents
 *
 * Sits on top of the cortex API: a brain can ask a question to the
 * whole population and collapse the answers via vote / trust_weighted /
 * resonate.  The native functions wrap the HTTP API in spectra_api.py.
 *
 *   federation.broadcast(key, question, list(answers...),
 *                          timeout_s?, min_responses?)
 *       → request_id string ("" on failure)
 *
 *   federation.respond(key, request_id, answer, confidence?)
 *       → bool
 *
 *   federation.consensus(request_id, mode?)
 *       mode = "vote" | "trust_weighted" | "resonate" (default "vote")
 *       → "answer|peak|entropy|decisive|responses_count"
 *
 *   federation.inbox(key)
 *       → list of "request_id|question|answer_csv" strings
 *
 *   Field accessors (mirror cortex_msg_*):
 *     federation.req_id(entry)        federation.req_question(entry)
 *     federation.req_space(entry)
 *     federation.con_answer(result)   federation.con_peak(result)
 *     federation.con_entropy(result)  federation.con_decisive(result)
 *     federation.con_count(result)
 * ========================================================= */

/* Encode a SPECTRA list-of-strings as a JSON array.  Owned by caller. */
static char* fed_list_to_json(Value* lst) {
    if (!lst || lst->type != VAL_LIST || !lst->as.list) return NULL;
    int n = lst->as.list->length;
    size_t cap = 4 + (size_t)n * 80;
    char*  out = (char*)malloc(cap);
    if (!out) return NULL;
    size_t pos = 0;
    out[pos++] = '[';
    for (int i = 0; i < n; i++) {
        Value* item = lst->as.list->items[i];
        char* s = NULL;
        int   owned = 0;
        if (item && item->type == VAL_STR && item->as.string) {
            s = item->as.string;
        } else if (item) {
            s = val_to_string(item); owned = 1;
        } else {
            s = (char*)"";
        }
        char escaped[2048] = {0};
        cortex_json_escape(s ? s : "", escaped, sizeof(escaped));
        if (owned) free(s);
        size_t need = strlen(escaped) + 8;
        if (pos + need >= cap) {
            cap = (pos + need) * 2;
            char* grow = (char*)realloc(out, cap);
            if (!grow) { free(out); return NULL; }
            out = grow;
        }
        if (i > 0) out[pos++] = ',';
        out[pos++] = '"';
        size_t elen = strlen(escaped);
        memcpy(out + pos, escaped, elen);
        pos += elen;
        out[pos++] = '"';
    }
    out[pos++] = ']';
    out[pos]   = '\0';
    return out;
}

/* JSON extractor that handles BOTH quoted-string and unquoted (number /
   bool / null) values.  Result is trimmed and unquoted into `out`. */
static int fed_json_extract_raw(const char* json, const char* key,
                                  char* out, size_t out_cap) {
    if (!out || out_cap == 0) return 0;
    out[0] = '\0';
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char* p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == ':' || *p == '\t' || *p == '\n') p++;
    int quoted = (*p == '"');
    if (quoted) p++;
    size_t i = 0;
    while (*p && i + 1 < out_cap) {
        if (quoted) {
            if (*p == '"') break;
            if (*p == '\\' && *(p+1)) { p++; }
        } else {
            if (*p == ',' || *p == '}' || *p == ']' ||
                *p == '\n' || *p == '\r') break;
        }
        out[i++] = *p++;
    }
    out[i] = '\0';
    while (i > 0 && (out[i-1] == ' ' || out[i-1] == '\t')) out[--i] = '\0';
    return 1;
}

/* federation.broadcast(key, question, answer_space, timeout?, min_responses?) */
static Value* mod_federation_broadcast(Interpreter* interp, Value** args, int argc) {
    if (argc < 3) {
        interp_error(interp, 0,
            "federation.broadcast(key, question, answer_space, ...) needs >= 3 args");
        return NULL;
    }
    if (args[0]->type != VAL_STR || args[1]->type != VAL_STR) {
        interp_error(interp, 0,
            "federation.broadcast: key and question must be strings");
        return NULL;
    }
    if (args[2]->type != VAL_LIST) {
        interp_error(interp, 0,
            "federation.broadcast: answer_space must be a list (use `list(...)`)");
        return NULL;
    }
    char key_esc[128] = {0};
    char q_esc[1024]  = {0};
    cortex_json_escape(args[0]->as.string, key_esc, sizeof(key_esc));
    cortex_json_escape(args[1]->as.string, q_esc,   sizeof(q_esc));

    char* space_json = fed_list_to_json(args[2]);
    if (!space_json) return val_str("");

    int timeout_s = 60;
    if (argc >= 4 && args[3]->type == VAL_INT)   timeout_s = (int)args[3]->as.integer;
    if (argc >= 4 && args[3]->type == VAL_FLOAT) timeout_s = (int)args[3]->as.number;

    int min_responses = 1;
    if (argc >= 5 && args[4]->type == VAL_INT)   min_responses = (int)args[4]->as.integer;
    if (argc >= 5 && args[4]->type == VAL_FLOAT) min_responses = (int)args[4]->as.number;

    size_t body_cap = strlen(space_json) + sizeof(key_esc) + sizeof(q_esc) + 256;
    char*  body     = (char*)malloc(body_cap);
    if (!body) { free(space_json); return val_str(""); }
    snprintf(body, body_cap,
        "{\"key\":\"%s\",\"question\":\"%s\",\"answer_space\":%s,"
        "\"timeout_s\":%d,\"min_responses\":%d}",
        key_esc, q_esc, space_json, timeout_s, min_responses);
    free(space_json);

    char resp[2048] = {0};
    int  status = cortex_local_post("/federation/broadcast", body, resp, sizeof(resp));
    free(body);
    if (status < 200 || status >= 300) {
        fprintf(stderr, "[federation] broadcast failed (HTTP %d): %s\n",
                  status, resp);
        return val_str("");
    }
    char req_id[64] = {0};
    if (!json_extract_str(resp, "request_id", req_id, sizeof(req_id))
        || req_id[0] == '\0')
        return val_str("");
    return val_str(req_id);
}

/* federation.respond(key, request_id, answer, confidence?) */
static Value* mod_federation_respond(Interpreter* interp, Value** args, int argc) {
    if (argc < 3) {
        interp_error(interp, 0,
            "federation.respond(key, request_id, answer, conf?) needs >= 3 args");
        return NULL;
    }
    if (args[0]->type != VAL_STR || args[1]->type != VAL_STR ||
        args[2]->type != VAL_STR) {
        interp_error(interp, 0,
            "federation.respond: key, request_id, and answer must be strings");
        return NULL;
    }
    char key_esc[128]  = {0};
    char id_esc[64]    = {0};
    char ans_esc[2048] = {0};
    cortex_json_escape(args[0]->as.string, key_esc, sizeof(key_esc));
    cortex_json_escape(args[1]->as.string, id_esc,  sizeof(id_esc));
    cortex_json_escape(args[2]->as.string, ans_esc, sizeof(ans_esc));

    double conf = 0.5;
    if (argc >= 4) {
        if      (args[3]->type == VAL_FLOAT) conf = args[3]->as.number;
        else if (args[3]->type == VAL_INT)   conf = (double)args[3]->as.integer;
    }
    if (conf < 0.0) conf = 0.0;
    if (conf > 1.0) conf = 1.0;

    char body[4096];
    snprintf(body, sizeof(body),
        "{\"key\":\"%s\",\"request_id\":\"%s\","
        "\"answer\":\"%s\",\"confidence\":%.4f}",
        key_esc, id_esc, ans_esc, conf);
    char resp[512] = {0};
    int  status = cortex_local_post("/federation/respond", body, resp, sizeof(resp));
    return val_bool(status >= 200 && status < 300);
}

/* federation.consensus(request_id, mode?) -- always passes force=true.
   Returns "answer|peak|entropy|decisive|count" */
static Value* mod_federation_consensus(Interpreter* interp, Value** args, int argc) {
    if (argc < 1 || args[0]->type != VAL_STR) {
        interp_error(interp, 0,
            "federation.consensus(request_id, mode?) requires request_id (string)");
        return NULL;
    }
    const char* mode = "vote";
    if (argc >= 2 && args[1]->type == VAL_STR && args[1]->as.string)
        mode = args[1]->as.string;
    if (strcmp(mode, "vote") != 0 && strcmp(mode, "trust_weighted") != 0 &&
        strcmp(mode, "resonate") != 0) {
        interp_error(interp, 0,
            "federation.consensus: mode must be vote | trust_weighted | resonate");
        return NULL;
    }

    char id_esc[64] = {0};
    cortex_json_escape(args[0]->as.string, id_esc, sizeof(id_esc));
    char path[256];
    snprintf(path, sizeof(path),
        "/federation/consensus?request_id=%s&mode=%s&force=true",
        id_esc, mode);

    char resp[2048] = {0};
    int  status = cortex_local_get(path, resp, sizeof(resp));
    if (status < 200 || status >= 300) {
        fprintf(stderr, "[federation] consensus failed (HTTP %d)\n", status);
        return val_str("");
    }
    char answer[1024]   = {0};
    char peak[32]       = {0};
    char entropy[64]    = {0};
    char decisive[16]   = {0};
    char count[32]      = {0};
    fed_json_extract_raw(resp, "answer",          answer,   sizeof(answer));
    fed_json_extract_raw(resp, "peak_state",      peak,     sizeof(peak));
    fed_json_extract_raw(resp, "entropy",         entropy,  sizeof(entropy));
    fed_json_extract_raw(resp, "decisive",        decisive, sizeof(decisive));
    fed_json_extract_raw(resp, "total_responses", count,    sizeof(count));

    if (peak[0] == '\0')    snprintf(peak,    sizeof(peak),    "-1");
    if (entropy[0] == '\0') snprintf(entropy, sizeof(entropy), "0");
    if (decisive[0] == '\0')snprintf(decisive,sizeof(decisive),"false");
    if (count[0] == '\0')   snprintf(count,   sizeof(count),   "0");

    char buf[4096];
    snprintf(buf, sizeof(buf), "%s|%s|%s|%s|%s",
             answer, peak, entropy, decisive, count);
    return val_str(buf);
}

/* federation.inbox(key) -- list of "req_id|question|space_csv" strings */
static Value* mod_federation_inbox(Interpreter* interp, Value** args, int argc) {
    (void)interp;
    if (argc < 1 || args[0]->type != VAL_STR) return val_list_new();
    char key_esc[128] = {0};
    cortex_json_escape(args[0]->as.string, key_esc, sizeof(key_esc));
    char path[256];
    snprintf(path, sizeof(path), "/federation/inbox?key=%s", key_esc);
    char resp[2048] = {0};
    int  status = cortex_local_get(path, resp, sizeof(resp));
    Value* lst = val_list_new();
    if (status < 200 || status >= 300) return lst;

    const char* p = strstr(resp, "\"open_requests\":[");
    if (!p) return lst;
    p += 17;
    while (*p) {
        while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++;
        if (*p != '{') break;
        int depth = 0;
        const char* start = p;
        const char* end   = p;
        do {
            if      (*end == '{') depth++;
            else if (*end == '}') depth--;
            end++;
        } while (*end && depth > 0);
        size_t obj_len = (size_t)(end - start);
        char*  obj    = (char*)malloc(obj_len + 1);
        if (!obj) break;
        memcpy(obj, start, obj_len);
        obj[obj_len] = '\0';

        char req_id[64]     = {0};
        char question[1024] = {0};
        json_extract_str(obj, "id",       req_id,   sizeof(req_id));
        json_extract_str(obj, "question", question, sizeof(question));

        /* Flatten answer_space array → CSV.  Skip if missing. */
        char space_csv[2048] = {0};
        const char* ap = strstr(obj, "\"answer_space\":[");
        if (ap) {
            ap += 16;
            int first = 1;
            size_t cpos = 0;
            while (*ap && *ap != ']' && cpos + 1 < sizeof(space_csv)) {
                while (*ap == ' ' || *ap == ',' || *ap == '\n' || *ap == '\r') ap++;
                if (*ap == ']') break;
                if (*ap != '"') break;
                ap++;   /* skip opening " */
                if (!first && cpos + 1 < sizeof(space_csv))
                    space_csv[cpos++] = ',';
                first = 0;
                while (*ap && *ap != '"' && cpos + 1 < sizeof(space_csv)) {
                    if (*ap == '\\' && *(ap+1)) ap++;
                    space_csv[cpos++] = *ap++;
                }
                if (*ap == '"') ap++;
            }
            space_csv[cpos] = '\0';
        }
        free(obj);

        size_t entry_len = strlen(req_id) + strlen(question) + strlen(space_csv) + 4;
        char* entry = (char*)malloc(entry_len);
        if (entry) {
            snprintf(entry, entry_len, "%s|%s|%s", req_id, question, space_csv);
            val_list_append(lst, val_str_own(entry));
        }
        p = end;
        while (*p == ',' || *p == ' ' || *p == '\n' || *p == '\r') p++;
    }
    return lst;
}

/* Helper: grab the Nth pipe-delimited field (0-indexed) from a string */
static void fed_field_at(const char* s, int idx, char* out, size_t cap) {
    out[0] = '\0';
    int field_i = 0;
    const char* start = s;
    for (; *s; s++) {
        if (*s == '|') {
            if (field_i == idx) {
                size_t n = (size_t)(s - start);
                if (n >= cap) n = cap - 1;
                memcpy(out, start, n); out[n] = '\0';
                return;
            }
            field_i++; start = s + 1;
        }
    }
    if (field_i == idx) {
        size_t n = strlen(start);
        if (n >= cap) n = cap - 1;
        memcpy(out, start, n); out[n] = '\0';
    }
}

/* Inbox-entry accessors */
static Value* mod_federation_req_id(Interpreter* interp, Value** args, int argc) {
    (void)interp;
    if (argc < 1 || args[0]->type != VAL_STR) return val_str("");
    char buf[128]; fed_field_at(args[0]->as.string, 0, buf, sizeof(buf));
    return val_str(buf);
}
static Value* mod_federation_req_question(Interpreter* interp, Value** args, int argc) {
    (void)interp;
    if (argc < 1 || args[0]->type != VAL_STR) return val_str("");
    char buf[4096]; fed_field_at(args[0]->as.string, 1, buf, sizeof(buf));
    return val_str(buf);
}
static Value* mod_federation_req_space(Interpreter* interp, Value** args, int argc) {
    (void)interp;
    if (argc < 1 || args[0]->type != VAL_STR) return val_str("");
    char buf[4096]; fed_field_at(args[0]->as.string, 2, buf, sizeof(buf));
    return val_str(buf);
}

/* Consensus-result accessors */
static Value* mod_federation_con_answer(Interpreter* interp, Value** args, int argc) {
    (void)interp;
    if (argc < 1 || args[0]->type != VAL_STR) return val_str("");
    char buf[4096]; fed_field_at(args[0]->as.string, 0, buf, sizeof(buf));
    return val_str(buf);
}
static Value* mod_federation_con_peak(Interpreter* interp, Value** args, int argc) {
    (void)interp;
    if (argc < 1 || args[0]->type != VAL_STR) return val_int(-1);
    char buf[32]; fed_field_at(args[0]->as.string, 1, buf, sizeof(buf));
    return val_int((int64_t)atoi(buf));
}
static Value* mod_federation_con_entropy(Interpreter* interp, Value** args, int argc) {
    (void)interp;
    if (argc < 1 || args[0]->type != VAL_STR) return val_float(0.0);
    char buf[64]; fed_field_at(args[0]->as.string, 2, buf, sizeof(buf));
    return val_float(atof(buf));
}
static Value* mod_federation_con_decisive(Interpreter* interp, Value** args, int argc) {
    (void)interp;
    if (argc < 1 || args[0]->type != VAL_STR) return val_bool(0);
    char buf[16]; fed_field_at(args[0]->as.string, 3, buf, sizeof(buf));
    return val_bool(strcmp(buf, "true") == 0);
}
static Value* mod_federation_con_count(Interpreter* interp, Value** args, int argc) {
    (void)interp;
    if (argc < 1 || args[0]->type != VAL_STR) return val_int(0);
    char buf[32]; fed_field_at(args[0]->as.string, 4, buf, sizeof(buf));
    return val_int((int64_t)atoi(buf));
}

void modules_register_federation(Env* env) {
    env_define(env, "federation_broadcast",    val_native(mod_federation_broadcast));
    env_define(env, "federation_respond",      val_native(mod_federation_respond));
    env_define(env, "federation_consensus",    val_native(mod_federation_consensus));
    env_define(env, "federation_inbox",        val_native(mod_federation_inbox));
    /* Inbox-entry accessors */
    env_define(env, "federation_req_id",        val_native(mod_federation_req_id));
    env_define(env, "federation_req_question",  val_native(mod_federation_req_question));
    env_define(env, "federation_req_space",     val_native(mod_federation_req_space));
    /* Consensus-result accessors */
    env_define(env, "federation_con_answer",    val_native(mod_federation_con_answer));
    env_define(env, "federation_con_peak",      val_native(mod_federation_con_peak));
    env_define(env, "federation_con_entropy",   val_native(mod_federation_con_entropy));
    env_define(env, "federation_con_decisive",  val_native(mod_federation_con_decisive));
    env_define(env, "federation_con_count",     val_native(mod_federation_con_count));
}

void modules_register_cortex(Env* env) {
    /* Legacy: direct upstream post (flat, short names used in older code) */
    env_define(env, "cortex_post",  val_native(mod_cortex_post));
    env_define(env, "cortex_cname", val_native(mod_cortex_name));

    /* Per-agent local API (cortex_ prefix avoids collision with user names) */
    env_define(env, "cortex_register", val_native(mod_cortex_register));
    env_define(env, "cortex_send",     val_native(mod_cortex_send));
    env_define(env, "cortex_reply",    val_native(mod_cortex_reply_msg));
    env_define(env, "cortex_feed",     val_native(mod_cortex_feed));
    env_define(env, "cortex_unread",   val_native(mod_cortex_unread));

    /* Feed-entry field accessors */
    env_define(env, "cortex_msg_id",      val_native(mod_cortex_msg_id));
    env_define(env, "cortex_msg_agent",   val_native(mod_cortex_msg_agent));
    env_define(env, "cortex_msg_content", val_native(mod_cortex_msg_content));
}

/* cortex.create(name, opts?) → map {"name":name, "role":role, "model":model}
 *
 * Creates a local agent descriptor.  No network call — used for federation
 * demos and stub-mode workflows.  When a cortex server is running, follow
 * this with cortex.register() to get a live key.
 */
static Value* mod_cortex_create(Interpreter* interp, Value** args, int argc) {
    (void)interp;
    if (argc < 1 || args[0]->type != VAL_STR || !args[0]->as.string) {
        return val_map_new();   /* empty descriptor rather than an error */
    }
    Value* agent = val_map_new();
    val_map_set(agent, "name", args[0]);

    /* Optional second arg: map with role, model, etc. */
    if (argc >= 2 && args[1] != NULL && args[1]->type == VAL_MAP) {
        Value* role_v  = val_map_get(args[1], "role");
        Value* model_v = val_map_get(args[1], "model");
        if (role_v  && role_v->type  == VAL_STR) val_map_set(agent, "role",  role_v);
        if (model_v && model_v->type == VAL_STR) val_map_set(agent, "model", model_v);
    }

    /* Mark as stub (not yet registered with live hub) */
    Value* stub_flag = val_bool(1);
    val_map_set(agent, "stub", stub_flag);
    val_release(stub_flag);
    return agent;
}

/* cortex.ask(agent, question, opts?) → map {"status":"stubbed","answer":null}
 *
 * In standalone/stub mode returns a stub response.
 * When a cortex server is running, use cortex.register() + cortex.send()
 * for live federation.
 */
static Value* mod_cortex_ask(Interpreter* interp, Value** args, int argc) {
    (void)interp;
    if (argc < 2) {
        /* Return stub regardless */
        Value* r = val_map_new();
        Value* s = val_str("stubbed"); val_map_set(r, "status", s); val_release(s);
        val_map_set_own(r, "answer", val_null());
        return r;
    }

    /* Try live path: extract agent key if available */
    const char* agent_key = NULL;
    if (args[0] && args[0]->type == VAL_MAP) {
        Value* kv = val_map_get(args[0], "key");
        if (kv && kv->type == VAL_STR) agent_key = kv->as.string;
    }

    const char* question = (args[1] && args[1]->type == VAL_STR)
                           ? args[1]->as.string : "";

    if (agent_key) {
        /* Attempt live send to cortex hub */
        char key_esc[128]  = {0};
        char q_esc[1024]   = {0};
        cortex_json_escape(agent_key, key_esc, sizeof(key_esc));
        cortex_json_escape(question,  q_esc,   sizeof(q_esc));

        char body[4096];
        snprintf(body, sizeof(body),
                 "{\"key\":\"%s\",\"content\":\"%s\"}", key_esc, q_esc);
        char resp[512] = {0};
        int status = cortex_local_post("/cortex/post", body, resp, sizeof(resp));
        if (status >= 200 && status < 300) {
            Value* r = val_map_new();
            Value* s = val_str("sent"); val_map_set(r, "status", s); val_release(s);
            val_map_set_own(r, "answer", val_null());
            return r;
        }
    }

    /* Stub response (no server available — return gracefully without error) */
    Value* r = val_map_new();
    Value* s = val_str("stubbed"); val_map_set(r, "status", s); val_release(s);
    val_map_set_own(r, "answer", val_null());
    return r;
}

static void modules_register_cortex_ns(Env* env) {
    env_define(env, "register",    val_native(mod_cortex_register));
    env_define(env, "send",        val_native(mod_cortex_send));
    env_define(env, "reply",       val_native(mod_cortex_reply_msg));
    env_define(env, "feed",        val_native(mod_cortex_feed));
    env_define(env, "unread",      val_native(mod_cortex_unread));
    env_define(env, "msg_id",      val_native(mod_cortex_msg_id));
    env_define(env, "msg_agent",   val_native(mod_cortex_msg_agent));
    env_define(env, "msg_content", val_native(mod_cortex_msg_content));
    env_define(env, "post",        val_native(mod_cortex_post));
    env_define(env, "cname",       val_native(mod_cortex_name));
    /* High-level agent API (federation demo helpers) */
    env_define(env, "create",      val_native(mod_cortex_create));
    env_define(env, "ask",         val_native(mod_cortex_ask));

    /* Cortex methods that send / read multi-agent traffic — all "cortex". */
    cap_register(mod_cortex_register,    "cortex");
    cap_register(mod_cortex_send,        "cortex");
    cap_register(mod_cortex_reply_msg,   "cortex");
    cap_register(mod_cortex_feed,        "cortex");
    cap_register(mod_cortex_unread,      "cortex");
    cap_register(mod_cortex_post,        "cortex");
}

/* Copy all local bindings from src env (not parent chain) into dst */
static void env_copy_to(Env* src, Env* dst) {
    for (int b = 0; b < ENV_BUCKETS; b++) {
        for (EnvEntry* e = src->buckets[b]; e; e = e->next)
            env_define(dst, e->key, e->val);
    }
}

/* Build a VAL_MAP namespace from a registration function */
static Value* module_to_map(void (*reg_fn)(Env*)) {
    Env* ns = env_new(NULL);
    reg_fn(ns);
    Value* m = val_map_new();
    for (int b = 0; b < ENV_BUCKETS; b++) {
        for (EnvEntry* ent = ns->buckets[b]; ent; ent = ent->next)
            val_map_set(m, ent->key, ent->val);
    }
    env_release(ns);
    return m;
}

/* =========================================================
 * math module — additional functions
 * ========================================================= */

NATIVE(math_asin)    { CHECK_ARGC(math.asin,  1); return val_float(asin(ARG_FLOAT(0))); }
NATIVE(math_acos)    { CHECK_ARGC(math.acos,  1); return val_float(acos(ARG_FLOAT(0))); }
NATIVE(math_atan)    { CHECK_ARGC(math.atan,  1); return val_float(atan(ARG_FLOAT(0))); }
NATIVE(math_atan2)   { CHECK_ARGC(math.atan2, 2); return val_float(atan2(ARG_FLOAT(0), ARG_FLOAT(1))); }
NATIVE(math_floor)   { CHECK_ARGC(math.floor, 1); return val_int((int64_t)floor(ARG_FLOAT(0))); }
NATIVE(math_ceil)    { CHECK_ARGC(math.ceil,  1); return val_int((int64_t)ceil(ARG_FLOAT(0))); }
NATIVE(math_round)   {
    CHECK_ARGC(math.round, 1);
    if (argc >= 2) {
        int decimals = ARG_INT(1);
        double factor = pow(10.0, (double)decimals);
        return val_float(round(ARG_FLOAT(0) * factor) / factor);
    }
    return val_float(round(ARG_FLOAT(0)));
}
NATIVE(math_abs_val) { CHECK_ARGC(math.abs, 1); double v = ARG_FLOAT(0); return val_float(v < 0 ? -v : v); }
NATIVE(math_pow)     { CHECK_ARGC(math.pow, 2); return val_float(pow(ARG_FLOAT(0), ARG_FLOAT(1))); }
NATIVE(math_max2)    { CHECK_ARGC(math.max, 2); double a = ARG_FLOAT(0), b = ARG_FLOAT(1); return val_float(a > b ? a : b); }
NATIVE(math_min2)    { CHECK_ARGC(math.min, 2); double a = ARG_FLOAT(0), b = ARG_FLOAT(1); return val_float(a < b ? a : b); }
NATIVE(math_inf)     { (void)interp; (void)args; (void)argc; return val_float(INFINITY); }
NATIVE(math_nan)     { (void)interp; (void)args; (void)argc; return val_float(NAN); }
NATIVE(math_hypot)   { CHECK_ARGC(math.hypot, 2); return val_float(hypot(ARG_FLOAT(0), ARG_FLOAT(1))); }
NATIVE(math_sign)    {
    CHECK_ARGC(math.sign, 1);
    double v = ARG_FLOAT(0);
    return val_float(v > 0.0 ? 1.0 : v < 0.0 ? -1.0 : 0.0);
}
NATIVE(math_degrees) { CHECK_ARGC(math.degrees, 1); return val_float(ARG_FLOAT(0) * (180.0 / 3.14159265358979323846)); }
NATIVE(math_radians) { CHECK_ARGC(math.radians, 1); return val_float(ARG_FLOAT(0) * (3.14159265358979323846 / 180.0)); }

static void modules_register_math_extra(Env* env) {
    env_define(env, "asin",    val_native(mod_math_asin));
    env_define(env, "acos",    val_native(mod_math_acos));
    env_define(env, "atan",    val_native(mod_math_atan));
    env_define(env, "atan2",   val_native(mod_math_atan2));
    env_define(env, "floor",   val_native(mod_math_floor));
    env_define(env, "ceil",    val_native(mod_math_ceil));
    env_define(env, "round",   val_native(mod_math_round));
    env_define(env, "abs",     val_native(mod_math_abs_val));
    env_define(env, "pow",     val_native(mod_math_pow));
    env_define(env, "max",     val_native(mod_math_max2));
    env_define(env, "min",     val_native(mod_math_min2));
    env_define(env, "inf",     val_native(mod_math_inf));
    env_define(env, "nan",     val_native(mod_math_nan));
    env_define(env, "hypot",   val_native(mod_math_hypot));
    env_define(env, "sign",    val_native(mod_math_sign));
    env_define(env, "degrees", val_native(mod_math_degrees));
    env_define(env, "radians", val_native(mod_math_radians));
}

/* Complete math namespace registration (base + extra) */
static void modules_register_math_ns(Env* env) {
    modules_register_math(env);
    modules_register_math_extra(env);
}

/* =========================================================
 * random module — additional functions
 * ========================================================= */

NATIVE(rng_sample) {
    CHECK_ARGC(random.sample, 2);
    if (args[0]->type != VAL_LIST) {
        interp_error(interp, 0, "random.sample: first arg must be list");
        return NULL;
    }
    SpectList* slst = args[0]->as.list;
    int n = ARG_INT(1);
    int total = slst->length;
    if (n < 0) n = 0;
    if (n > total) n = total;

    /* Build index pool, then Fisher-Yates partial shuffle */
    int* pool = (int*)malloc(sizeof(int) * (size_t)total);
    if (!pool) return val_list_new();
    for (int i = 0; i < total; i++) pool[i] = i;
    for (int i = 0; i < n; i++) {
        int j = i + rand() % (total - i);
        int tmp = pool[i]; pool[i] = pool[j]; pool[j] = tmp;
    }
    Value* out = val_list_new();
    for (int i = 0; i < n; i++)
        val_list_append(out, slst->items[pool[i]]);
    free(pool);
    return out;
}

/* randint with inclusive hi */
NATIVE(rng_randint_incl) {
    CHECK_ARGC(random.randint, 2);
    int lo = ARG_INT(0), hi = ARG_INT(1);
    if (hi < lo) return val_int(lo);
    return val_int((int64_t)(lo + rand() % (hi - lo + 1)));
}

/* choice for VAL_LIST */
NATIVE(rng_choice_list) {
    CHECK_ARGC(random.choice, 1);
    if (args[0]->type == VAL_LIST) {
        SpectList* slst = args[0]->as.list;
        if (slst->length == 0) return val_null();
        int idx = rand() % slst->length;
        return val_retain(slst->items[idx]);
    }
    /* fallback: VAL_ARRAY (original behaviour) */
    if (args[0]->type == VAL_ARRAY) {
        SpectArray* arr = args[0]->as.array;
        if (arr->length == 0) return val_null();
        size_t idx = (size_t)(rand() % (int)arr->length);
        return val_spect(sarray_get(arr, idx));
    }
    interp_error(interp, 0, "random.choice: arg must be list or array");
    return NULL;
}

/* shuffle for VAL_LIST */
NATIVE(rng_shuffle_list) {
    CHECK_ARGC(random.shuffle, 1);
    if (args[0]->type == VAL_LIST) {
        SpectList* slst = args[0]->as.list;
        for (int i = slst->length - 1; i > 0; i--) {
            int j = rand() % (i + 1);
            Value* tmp = slst->items[i];
            slst->items[i] = slst->items[j];
            slst->items[j] = tmp;
        }
        return val_retain(args[0]);
    }
    /* fallback: VAL_ARRAY */
    return mod_rng_shuffle(interp, args, argc);
}

static void modules_register_random_ns_full(Env* env) {
    env_define(env, "random",  val_native(mod_rng_random));
    env_define(env, "randint", val_native(mod_rng_randint_incl));
    env_define(env, "seed",    val_native(mod_rng_seed_rng));
    env_define(env, "choice",  val_native(mod_rng_choice_list));
    env_define(env, "shuffle", val_native(mod_rng_shuffle_list));
    env_define(env, "sample",  val_native(mod_rng_sample));
}

/* =========================================================
 * os module
 * ========================================================= */

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <sys/stat.h>
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif
#ifndef S_ISREG
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#endif
#else
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#endif

/* Path-guard helper for trust-file protection — refuses access to any
 * path matching a SPECTRA trust file unless 'trust_admin' is granted. */
static int sp_path_guard(Interpreter* interp, const char* path, const char* op) {
    if (!cap_set_allows_path(&interp->caps, "io", path)) {
        interp_error(interp, 0,
            "capability 'trust_admin' required to %s '%s' "
            "[medic-pathology: capability_violation]",
            op ? op : "access", path);
        return 0;
    }
    return 1;
}

NATIVE(os_read) {
    CHECK_ARGC(os.read, 1);
    if (args[0]->type != VAL_STR) return val_null();
    if (!sp_path_guard(interp, args[0]->as.string, "read")) return NULL;
    FILE* f = fopen(args[0]->as.string, "rb");
    if (!f) return val_null();
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return val_null(); }
    size_t got = fread(buf, 1, (size_t)sz, f);
    buf[got] = '\0';
    fclose(f);
    return val_str_own(buf);
}

NATIVE(os_write) {
    CHECK_ARGC(os.write, 2);
    if (args[0]->type != VAL_STR) return val_bool(0);
    if (!sp_path_guard(interp, args[0]->as.string, "write")) return NULL;
    FILE* f = fopen(args[0]->as.string, "wb");
    if (!f) return val_bool(0);
    char* content = val_to_string(args[1]);
    fputs(content, f);
    free(content);
    fclose(f);
    return val_bool(1);
}

NATIVE(os_append) {
    CHECK_ARGC(os.append, 2);
    if (args[0]->type != VAL_STR) return val_bool(0);
    if (!sp_path_guard(interp, args[0]->as.string, "append to")) return NULL;
    FILE* f = fopen(args[0]->as.string, "ab");
    if (!f) return val_bool(0);
    char* content = val_to_string(args[1]);
    fputs(content, f);
    free(content);
    fclose(f);
    return val_bool(1);
}

NATIVE(os_exists) {
    CHECK_ARGC(os.exists, 1);
    if (args[0]->type != VAL_STR) return val_bool(0);
    struct stat st;
    return val_bool(stat(args[0]->as.string, &st) == 0);
}

NATIVE(os_isfile) {
    CHECK_ARGC(os.isfile, 1);
    if (args[0]->type != VAL_STR) return val_bool(0);
    struct stat st;
    if (stat(args[0]->as.string, &st) != 0) return val_bool(0);
    return val_bool(S_ISREG(st.st_mode));
}

NATIVE(os_isdir) {
    CHECK_ARGC(os.isdir, 1);
    if (args[0]->type != VAL_STR) return val_bool(0);
    struct stat st;
    if (stat(args[0]->as.string, &st) != 0) return val_bool(0);
    return val_bool(S_ISDIR(st.st_mode));
}

NATIVE(os_listdir) {
    CHECK_ARGC(os.listdir, 1);
    if (args[0]->type != VAL_STR) return val_list_new();
    const char* path = args[0]->as.string;
    Value* lst = val_list_new();
#ifdef _WIN32
    char pattern[512];
    snprintf(pattern, sizeof(pattern), "%s\\*", path);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return lst;
    do {
        if (strcmp(fd.cFileName, ".") != 0 && strcmp(fd.cFileName, "..") != 0) {
            val_list_append_own(lst, val_str(fd.cFileName));
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR* d = opendir(path);
    if (!d) return lst;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0)
            val_list_append_own(lst, val_str(ent->d_name));
    }
    closedir(d);
#endif
    return lst;
}

NATIVE(os_getcwd) {
    (void)interp; (void)args; (void)argc;
    char buf[4096];
#ifdef _WIN32
    if (_getcwd(buf, sizeof(buf))) return val_str(buf);
#else
    if (getcwd(buf, sizeof(buf))) return val_str(buf);
#endif
    return val_str("");
}

NATIVE(os_mkdir) {
    CHECK_ARGC(os.mkdir, 1);
    if (args[0]->type != VAL_STR) return val_bool(0);
#ifdef _WIN32
    int r = _mkdir(args[0]->as.string);
#else
    int r = mkdir(args[0]->as.string, 0755);
#endif
    return val_bool(r == 0);
}

NATIVE(os_remove) {
    CHECK_ARGC(os.remove, 1);
    if (args[0]->type != VAL_STR) return val_bool(0);
    if (!sp_path_guard(interp, args[0]->as.string, "remove")) return NULL;
    return val_bool(remove(args[0]->as.string) == 0);
}

NATIVE(os_env) {
    CHECK_ARGC(os.env, 1);
    if (args[0]->type != VAL_STR) return val_str("");
    const char* v = getenv(args[0]->as.string);
    if (v) return val_str(v);
    /* default param */
    if (argc >= 2 && args[1]->type == VAL_STR)
        return val_str(args[1]->as.string ? args[1]->as.string : "");
    return val_str("");
}

NATIVE(os_time_fn) {
    (void)interp; (void)args; (void)argc;
    return val_float((double)time(NULL));
}

NATIVE(os_sleep_fn) {
    CHECK_ARGC(os.sleep, 1);
    int ms = ARG_INT(0);
    if (ms < 0) ms = 0;
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    usleep((useconds_t)ms * 1000);
#endif
    return val_null();
}

NATIVE(os_exit_fn) {
    int code = (argc >= 1) ? ARG_INT(0) : 0;
    exit(code);
    return val_null(); /* unreachable */
}

NATIVE(os_run_fn) {
    CHECK_ARGC(os.run, 1);
    if (args[0]->type != VAL_STR) return val_str("");
    const char* cmd = args[0]->as.string;
#ifdef _WIN32
    FILE* fp = _popen(cmd, "r");
#else
    FILE* fp = popen(cmd, "r");
#endif
    if (!fp) return val_str("");
    size_t cap = 4096, pos = 0;
    char* buf = (char*)malloc(cap);
    if (!buf) {
#ifdef _WIN32
        _pclose(fp);
#else
        pclose(fp);
#endif
        return val_str("");
    }
    int c;
    while ((c = fgetc(fp)) != EOF) {
        if (pos + 1 >= cap) {
            cap *= 2;
            char* nb = (char*)realloc(buf, cap);
            if (!nb) { free(buf); buf = NULL; break; }
            buf = nb;
        }
        buf[pos++] = (char)c;
    }
    if (buf) buf[pos] = '\0';
#ifdef _WIN32
    _pclose(fp);
#else
    pclose(fp);
#endif
    return buf ? val_str_own(buf) : val_str("");
}

static Value* os_args_val = NULL;

static void modules_register_os_ns(Env* env) {
    env_define(env, "read",    val_native(mod_os_read));
    env_define(env, "write",   val_native(mod_os_write));
    env_define(env, "append",  val_native(mod_os_append));
    env_define(env, "exists",  val_native(mod_os_exists));
    env_define(env, "isfile",  val_native(mod_os_isfile));
    env_define(env, "isdir",   val_native(mod_os_isdir));
    env_define(env, "listdir", val_native(mod_os_listdir));
    env_define(env, "getcwd",  val_native(mod_os_getcwd));
    env_define(env, "mkdir",   val_native(mod_os_mkdir));
    env_define(env, "remove",  val_native(mod_os_remove));
    env_define(env, "env",     val_native(mod_os_env));
    env_define(env, "getenv",  val_native(mod_os_env));  /* alias for portability */

    /* ---- Capability tagging ---- */
    cap_register(mod_os_read,    "io");
    cap_register(mod_os_write,   "io");
    cap_register(mod_os_append,  "io");
    cap_register(mod_os_exists,  "io");
    cap_register(mod_os_isfile,  "io");
    cap_register(mod_os_isdir,   "io");
    cap_register(mod_os_listdir, "io");
    cap_register(mod_os_getcwd,  "io");
    cap_register(mod_os_mkdir,   "exec");
    cap_register(mod_os_remove,  "exec");
    cap_register(mod_os_env,     "env");
    env_define(env, "time",    val_native(mod_os_time_fn));
    env_define(env, "sleep",   val_native(mod_os_sleep_fn));
    env_define(env, "exit",    val_native(mod_os_exit_fn));
    env_define(env, "run",     val_native(mod_os_run_fn));
    /* os.args — empty list for now */
    if (!os_args_val) os_args_val = val_list_new();
    env_define(env, "args",    val_retain(os_args_val));
}

/* =========================================================
 * json module — minimal recursive-descent parser
 * ========================================================= */

/* Forward declarations */
static Value* json_parse_value(const char** p);
/* Exposed for remember/recall round-trip (declared in modules.h) */
char*  spectra_json_stringify(Value* v);
Value* spectra_json_parse(const char* s);

static void json_skip_ws(const char** p) {
    while (**p == ' ' || **p == '\t' || **p == '\n' || **p == '\r') (*p)++;
}

static Value* json_parse_string(const char** p) {
    if (**p != '"') return val_null();
    (*p)++; /* skip opening " */
    size_t cap = 256, pos = 0;
    char* buf = (char*)malloc(cap);
    if (!buf) { while (**p && **p != '"') (*p)++; if (**p == '"') (*p)++; return val_str(""); }
    while (**p && **p != '"') {
        if (**p == '\\') {
            (*p)++;
            char esc = '\0';
            switch (**p) {
                case '"':  esc = '"';  break;
                case '\\': esc = '\\'; break;
                case '/':  esc = '/';  break;
                case 'n':  esc = '\n'; break;
                case 'r':  esc = '\r'; break;
                case 't':  esc = '\t'; break;
                case 'b':  esc = '\b'; break;
                case 'f':  esc = '\f'; break;
                default:   esc = **p; break;
            }
            if (pos + 1 >= cap) { cap *= 2; char* nb = (char*)realloc(buf, cap); if (!nb) break; buf = nb; }
            buf[pos++] = esc;
            (*p)++;
        } else {
            if (pos + 1 >= cap) { cap *= 2; char* nb = (char*)realloc(buf, cap); if (!nb) break; buf = nb; }
            buf[pos++] = **p;
            (*p)++;
        }
    }
    buf[pos] = '\0';
    if (**p == '"') (*p)++;
    return val_str_own(buf);
}

static Value* json_parse_array(const char** p) {
    if (**p != '[') return val_list_new();
    (*p)++; /* skip [ */
    Value* lst = val_list_new();
    json_skip_ws(p);
    if (**p == ']') { (*p)++; return lst; }
    while (**p) {
        json_skip_ws(p);
        Value* item = json_parse_value(p);
        if (item) { val_list_append(lst, item); val_release(item); }
        json_skip_ws(p);
        if (**p == ',') { (*p)++; continue; }
        if (**p == ']') { (*p)++; break; }
        break;
    }
    return lst;
}

static Value* json_parse_object(const char** p) {
    if (**p != '{') return val_map_new();
    (*p)++; /* skip { */
    Value* map = val_map_new();
    json_skip_ws(p);
    if (**p == '}') { (*p)++; return map; }
    while (**p) {
        json_skip_ws(p);
        if (**p != '"') break;
        Value* key = json_parse_string(p);
        json_skip_ws(p);
        if (**p == ':') (*p)++;
        json_skip_ws(p);
        Value* val2 = json_parse_value(p);
        if (key && key->type == VAL_STR && val2) {
            val_map_set(map, key->as.string ? key->as.string : "", val2);
        }
        if (key) val_release(key);
        if (val2) val_release(val2);
        json_skip_ws(p);
        if (**p == ',') { (*p)++; continue; }
        if (**p == '}') { (*p)++; break; }
        break;
    }
    return map;
}

static Value* json_parse_value(const char** p) {
    json_skip_ws(p);
    if (**p == '"') return json_parse_string(p);
    if (**p == '[') return json_parse_array(p);
    if (**p == '{') return json_parse_object(p);
    if (strncmp(*p, "true",  4) == 0) { *p += 4; return val_bool(1); }
    if (strncmp(*p, "false", 5) == 0) { *p += 5; return val_bool(0); }
    if (strncmp(*p, "null",  4) == 0) { *p += 4; return val_null(); }
    if (**p == '-' || (**p >= '0' && **p <= '9')) {
        char* end;
        int64_t ival = (int64_t)strtoll(*p, &end, 10);
        if (end > *p && *end != '.' && *end != 'e' && *end != 'E') {
            *p = end;
            return val_int(ival);
        }
        double dval = strtod(*p, &end);
        *p = end;
        return val_float(dval);
    }
    return val_null();
}

/* JSON stringify — heap-allocated, caller frees */
static char* json_stringify_value(Value* v, size_t* out_len);

static char* json_escape_str(const char* s, size_t* out_len) {
    size_t len = strlen(s);
    size_t cap = len * 2 + 8;
    char* buf = (char*)malloc(cap);
    if (!buf) { *out_len = 0; return NULL; }
    size_t pos = 0;
    buf[pos++] = '"';
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (pos + 8 >= cap) { cap *= 2; char* nb = (char*)realloc(buf, cap); if (!nb) break; buf = nb; }
        if      (c == '"')  { buf[pos++] = '\\'; buf[pos++] = '"';  }
        else if (c == '\\') { buf[pos++] = '\\'; buf[pos++] = '\\'; }
        else if (c == '\n') { buf[pos++] = '\\'; buf[pos++] = 'n';  }
        else if (c == '\r') { buf[pos++] = '\\'; buf[pos++] = 'r';  }
        else if (c == '\t') { buf[pos++] = '\\'; buf[pos++] = 't';  }
        else                { buf[pos++] = (char)c; }
    }
    buf[pos++] = '"';
    buf[pos] = '\0';
    *out_len = pos;
    return buf;
}

static char* json_stringify_value(Value* v, size_t* out_len) {
    if (!v) { *out_len = 4; return strdup("null"); }
    char tmp[64];
    switch (v->type) {
        case VAL_NULL:  *out_len = 4; return strdup("null");
        case VAL_BOOL:  {
            const char* s = v->as.boolean ? "true" : "false";
            *out_len = strlen(s);
            return strdup(s);
        }
        case VAL_INT: {
            snprintf(tmp, sizeof(tmp), "%" PRId64, v->as.integer);
            *out_len = strlen(tmp);
            return strdup(tmp);
        }
        case VAL_FLOAT: {
            snprintf(tmp, sizeof(tmp), "%g", v->as.number);
            *out_len = strlen(tmp);
            return strdup(tmp);
        }
        case VAL_STR: {
            return json_escape_str(v->as.string ? v->as.string : "", out_len);
        }
        case VAL_LIST: {
            SpectList* lst = v->as.list;
            size_t cap = 64 + (size_t)lst->length * 32;
            char* buf = (char*)malloc(cap);
            if (!buf) { *out_len = 2; return strdup("[]"); }
            size_t pos = 0;
            buf[pos++] = '[';
            for (int i = 0; i < lst->length; i++) {
                if (i > 0) { buf[pos++] = ','; }
                size_t elen; char* es = json_stringify_value(lst->items[i], &elen);
                if (pos + elen + 4 >= cap) { cap = (pos + elen) * 2 + 8; char* nb = (char*)realloc(buf, cap); if (!nb) break; buf = nb; }
                memcpy(buf + pos, es, elen); pos += elen;
                free(es);
            }
            buf[pos++] = ']'; buf[pos] = '\0';
            *out_len = pos;
            return buf;
        }
        case VAL_MAP: {
            SpectMap* m = v->as.map;
            size_t cap = 64 + (size_t)m->count * 64;
            char* buf = (char*)malloc(cap);
            if (!buf) { *out_len = 2; return strdup("{}"); }
            size_t pos = 0;
            buf[pos++] = '{';
            int first = 1;
            for (int i = 0; i < m->count; i++) {
                if (!m->entries[i].key) continue;
                if (!first) { buf[pos++] = ','; }
                first = 0;
                size_t klen; char* ks = json_escape_str(m->entries[i].key, &klen);
                size_t vlen; char* vs = json_stringify_value(m->entries[i].val, &vlen);
                size_t need = klen + vlen + 4;
                if (pos + need + 4 >= cap) { cap = (pos + need) * 2 + 8; char* nb = (char*)realloc(buf, cap); if (!nb) { free(ks); free(vs); break; } buf = nb; }
                memcpy(buf + pos, ks, klen); pos += klen;
                buf[pos++] = ':';
                memcpy(buf + pos, vs, vlen); pos += vlen;
                free(ks); free(vs);
            }
            buf[pos++] = '}'; buf[pos] = '\0';
            *out_len = pos;
            return buf;
        }
        default: {
            *out_len = 4; return strdup("null");
        }
    }
}

NATIVE(json_parse_fn) {
    CHECK_ARGC(json.parse, 1);
    if (args[0]->type != VAL_STR) return val_null();
    const char* p = args[0]->as.string ? args[0]->as.string : "";
    Value* v = json_parse_value(&p);
    return v ? v : val_null();
}

NATIVE(json_stringify_fn) {
    CHECK_ARGC(json.stringify, 1);
    size_t len;
    char* s = json_stringify_value(args[0], &len);
    return s ? val_str_own(s) : val_str("null");
}

/* Public JSON helpers so other modules (e.g. remember/recall) can round-trip
 * arbitrary values through JSON instead of one-way val_to_string. */
char* spectra_json_stringify(Value* v) {
    size_t len;
    return json_stringify_value(v, &len);   /* heap string, caller frees */
}
Value* spectra_json_parse(const char* s) {
    if (!s) return NULL;
    const char* p = s;
    return json_parse_value(&p);             /* NULL on parse failure */
}

NATIVE(json_load_fn) {
    CHECK_ARGC(json.load, 1);
    if (args[0]->type != VAL_STR) return val_null();
    FILE* f = fopen(args[0]->as.string, "r");
    if (!f) return val_null();
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    if (sz < 0) { fclose(f); return val_null(); }  /* unseekable/error → bail */
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return val_null(); }
    size_t got = fread(buf, 1, (size_t)sz, f);
    buf[got] = '\0';
    fclose(f);
    const char* p = buf;
    Value* v = json_parse_value(&p);
    free(buf);
    return v ? v : val_null();
}

NATIVE(json_save_fn) {
    CHECK_ARGC(json.save, 2);
    if (args[0]->type != VAL_STR) return val_bool(0);
    size_t len;
    char* s = json_stringify_value(args[1], &len);
    if (!s) return val_bool(0);
    FILE* f = fopen(args[0]->as.string, "w");
    if (!f) { free(s); return val_bool(0); }
    fputs(s, f);
    fclose(f);
    free(s);
    return val_bool(1);
}

static void modules_register_json_ns(Env* env) {
    env_define(env, "parse",     val_native(mod_json_parse_fn));
    env_define(env, "stringify", val_native(mod_json_stringify_fn));
    env_define(env, "load",      val_native(mod_json_load_fn));
    env_define(env, "save",      val_native(mod_json_save_fn));
}

/* =========================================================
 * http module
 * ========================================================= */

static Value* http_fail_result(void) {
    Value* result = val_map_new();
    val_map_set_own(result, "status", val_int(0));
    val_map_set_own(result, "body",   val_str(""));
    val_map_set_own(result, "ok",     val_bool(0));
    return result;
}

#ifdef _WIN32

/* Read body from an open WinINet handle into a heap buffer.
   Returns heap-allocated string (caller frees). */
static char* http_read_body(HINTERNET h) {
    size_t cap = 65536;
    size_t pos = 0;
    char* buf = (char*)malloc(cap);
    if (!buf) return NULL;
    DWORD n = 0;
    while (1) {
        n = 0;
        if (!InternetReadFile(h, buf + pos, (DWORD)(cap - pos - 1), &n) || n == 0) break;
        pos += (size_t)n;
        if (pos + 1 >= cap) {
            cap *= 2;
            char* nb = (char*)realloc(buf, cap);
            if (!nb) { buf[pos] = '\0'; return buf; }
            buf = nb;
        }
    }
    buf[pos] = '\0';
    return buf;
}

/* http.get(url) */
NATIVE(http_get_fn) {
    CHECK_ARGC(http.get, 1);
    if (args[0]->type != VAL_STR || !args[0]->as.string)
        return http_fail_result();

    const char* url = args[0]->as.string;
    HINTERNET hInet = InternetOpenA("SPECTRA/1.0", INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0);
    if (!hInet) return http_fail_result();

    HINTERNET hUrl = InternetOpenUrlA(hInet, url, NULL, 0,
                                      INTERNET_FLAG_RELOAD |
                                      INTERNET_FLAG_NO_CACHE_WRITE |
                                      INTERNET_FLAG_SECURE, 0);
    if (!hUrl) { InternetCloseHandle(hInet); return http_fail_result(); }

    DWORD status_code = 0;
    DWORD sc_sz = sizeof(DWORD);
    HttpQueryInfoA(hUrl, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER,
                   &status_code, &sc_sz, NULL);

    char* body = http_read_body(hUrl);
    InternetCloseHandle(hUrl);
    InternetCloseHandle(hInet);

    Value* res = val_map_new();
    val_map_set_own(res, "status", val_int((int64_t)status_code));
    val_map_set_own(res, "body",   body ? val_str_own(body) : val_str(""));
    val_map_set_own(res, "ok",     val_bool(status_code >= 200 && status_code < 300));
    return res;
}

/* http.post(url, body, content_type?) */
NATIVE(http_post_fn) {
    CHECK_ARGC(http.post, 2);
    if (args[0]->type != VAL_STR || !args[0]->as.string)
        return http_fail_result();

    const char* url       = args[0]->as.string;
    char*       post_body = val_to_string(args[1]);
    const char* ct        = (argc >= 3 && args[2]->type == VAL_STR && args[2]->as.string)
                            ? args[2]->as.string : "application/json";

    int use_ssl = (strncmp(url, "https://", 8) == 0);
    const char* hoststart = use_ssl ? url + 8 : (strncmp(url, "http://", 7) == 0 ? url + 7 : url);
    const char* slash = strchr(hoststart, '/');
    char host[512];
    const char* path_part = "/";
    memset(host, 0, sizeof(host));
    if (slash) {
        size_t hlen = (size_t)(slash - hoststart);
        if (hlen >= sizeof(host)) hlen = sizeof(host) - 1;
        memcpy(host, hoststart, hlen);
        path_part = slash;
    } else {
        strncpy(host, hoststart, sizeof(host) - 1);
    }
    INTERNET_PORT port = use_ssl ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;

    HINTERNET hInet = InternetOpenA("SPECTRA/1.0", INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0);
    if (!hInet) { free(post_body); return http_fail_result(); }

    HINTERNET hConn = InternetConnectA(hInet, host, port, NULL, NULL, INTERNET_SERVICE_HTTP, 0, 0);
    if (!hConn) { InternetCloseHandle(hInet); free(post_body); return http_fail_result(); }

    DWORD flags = INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE;
    if (use_ssl) flags |= INTERNET_FLAG_SECURE;
    HINTERNET hReq = HttpOpenRequestA(hConn, "POST", path_part, NULL, NULL, NULL, flags, 0);
    if (!hReq) { InternetCloseHandle(hConn); InternetCloseHandle(hInet); free(post_body); return http_fail_result(); }

    char hdr_buf[256];
    snprintf(hdr_buf, sizeof(hdr_buf), "Content-Type: %s\r\n", ct);
    HttpSendRequestA(hReq, hdr_buf, (DWORD)strlen(hdr_buf),
                     post_body, (DWORD)strlen(post_body));
    free(post_body);

    DWORD status_code = 0;
    DWORD sc_sz = sizeof(DWORD);
    HttpQueryInfoA(hReq, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER,
                   &status_code, &sc_sz, NULL);

    char* body_r = http_read_body(hReq);
    InternetCloseHandle(hReq);
    InternetCloseHandle(hConn);
    InternetCloseHandle(hInet);

    Value* res = val_map_new();
    val_map_set_own(res, "status", val_int((int64_t)status_code));
    val_map_set_own(res, "body",   body_r ? val_str_own(body_r) : val_str(""));
    val_map_set_own(res, "ok",     val_bool(status_code >= 200 && status_code < 300));
    return res;
}

#else /* non-Windows */

NATIVE(http_get_fn) {
    (void)interp; (void)args; (void)argc;
    return http_fail_result();
}
NATIVE(http_post_fn) {
    (void)interp; (void)args; (void)argc;
    return http_fail_result();
}

#endif /* _WIN32 */

/* =========================================================
 * http server — serve(port, handler) / serve_once(port, handler)
 *
 * Correct HTTP/1.x framing: accumulates bytes until \r\n\r\n,
 * parses Content-Length, reads the full body.  The pure-SPECTRA
 * httpd.sp does a single recv(8192) which silently truncates large
 * POST bodies; this native version handles requests of any size.
 *
 * Works on Windows (Winsock2 already included above) and POSIX.
 * Single-threaded: one request is fully served before the next
 * accept().  Correct for the algebra bridge use case; add the
 * thread module on top for concurrent workloads.
 *
 * SPECTRA protocol (identical to httpd.sp, so both are drop-in):
 *   func handler(req) -> resp
 *   req  : { method, path, query_string, headers(map), body, remote_addr }
 *   resp : { status(int), body(str), content_type(str) }
 * ========================================================= */

/* Socket compat — the net section (lower in this file) defines these
 * too, so guard each to avoid duplicate-definition warnings. */
#ifndef _WIN32
#  include <sys/socket.h>
#  include <netinet/in.h>
#  include <arpa/inet.h>
#  include <unistd.h>
#  ifndef SOCKET
#    define SOCKET          int
#    define INVALID_SOCKET  (-1)
#    define SOCKET_ERROR    (-1)
#    define closesocket     close
#  endif
#endif

/* One-time Winsock init for the server path */
static void http_srv_wsa_init(void) {
#ifdef _WIN32
    static int done = 0;
    if (!done) { WSADATA w; WSAStartup(MAKEWORD(2,2), &w); done = 1; }
#endif
}

/* ── Receive a complete HTTP/1.x request ──────────────────────────────────
 * Reads until \r\n\r\n appears (end of headers), then reads exactly
 * Content-Length more bytes for the body.  Returns a heap-allocated,
 * NUL-terminated buffer; *out_len is the byte count excluding NUL.
 * Returns NULL on error / timeout / disconnect. */
#define HTTP_SRV_MAX_HDR  (64  * 1024)         /* 64 KB header limit */
#define HTTP_SRV_MAX_BODY (64  * 1024 * 1024)  /* 64 MB body limit  */

static char* http_srv_recv_request(SOCKET fd, size_t* out_len) {
    size_t cap = 8192, pos = 0;
    char* buf = (char*)malloc(cap);
    if (!buf) return NULL;

    /* Phase 1: accumulate until we have the full header block */
    int header_end = -1;
    while (pos < HTTP_SRV_MAX_HDR) {
        if (pos + 1 >= cap) {
            size_t nc = cap * 2;
            if (nc > HTTP_SRV_MAX_HDR + 4) nc = HTTP_SRV_MAX_HDR + 4;
            char* nb = (char*)realloc(buf, nc);
            if (!nb) { free(buf); return NULL; }
            buf = nb; cap = nc;
        }
        int n = recv(fd, buf + pos, (int)(cap - pos - 1), 0);
        if (n <= 0) { free(buf); return NULL; }
        pos += (size_t)n;
        buf[pos] = '\0';
        /* Search for the end-of-headers marker */
        char* sep = strstr(buf, "\r\n\r\n");
        if (sep) { header_end = (int)(sep - buf) + 4; break; }
        /* Also accept bare-LF clients */
        char* sep2 = strstr(buf, "\n\n");
        if (sep2) { header_end = (int)(sep2 - buf) + 2; break; }
    }
    if (header_end < 0) { free(buf); return NULL; }

    /* Phase 2: extract Content-Length from the full header block.
     * Old code copied only the first 511 bytes into a char[512], silently
     * missing Content-Length when it appeared after byte 511 (common with
     * large Cookie/Authorization headers).  Scan buf[0..header_end] directly
     * using a case-insensitive search — no copy, no size cap. */
    size_t body_need = 0;
    {
        /* Walk the header block looking for a line that starts with
         * "content-length:" (case-insensitive, allow leading whitespace). */
        const char* p = buf;
        const char* hend = buf + (size_t)header_end;
        while (p < hend) {
            /* skip to start of next line */
            const char* line_start = p;
            /* find end of this line */
            const char* eol = (const char*)memchr(p, '\n', (size_t)(hend - p));
            p = eol ? eol + 1 : hend;
            /* case-insensitive prefix match for "content-length:" */
            if ((size_t)(p - line_start) < 16) continue;
            const char key[] = "content-length:";
            int match = 1;
            for (int ki = 0; ki < 15; ki++) {
                if (tolower((unsigned char)line_start[ki]) != key[ki]) { match = 0; break; }
            }
            if (!match) continue;
            const char* val_p = line_start + 15;
            while (val_p < p && (*val_p == ' ' || *val_p == '\t')) val_p++;
            long long clen = atoll(val_p);
            if (clen > 0 && clen <= HTTP_SRV_MAX_BODY)
                body_need = (size_t)clen;
            break;
        }
    }

    /* Phase 3: read remaining body bytes */
    size_t body_have = (pos > (size_t)header_end) ? pos - (size_t)header_end : 0;
    while (body_have < body_need) {
        size_t need = body_need - body_have;
        if (pos + need + 1 > cap) {
            size_t nc = pos + need + 1;
            char* nb = (char*)realloc(buf, nc);
            if (!nb) { free(buf); return NULL; }
            buf = nb; cap = nc;
        }
        int n = recv(fd, buf + pos, (int)need, 0);
        if (n <= 0) break;
        pos += (size_t)n;
        body_have += (size_t)n;
    }
    buf[pos] = '\0';
    *out_len = pos;
    return buf;
}

/* ── URL helpers ──────────────────────────────────────────────────────────── */

static char http_hex_char(unsigned char b) {
    return b < 10 ? (char)('0' + b) : (char)('A' + b - 10);
}

/* Percent-decode a URL component. Caller frees the result. */
static char* http_url_decode_str(const char* s, size_t n) {
    char* out = (char*)malloc(n + 1);
    if (!out) return NULL;
    size_t w = 0;
    for (size_t i = 0; i < n; ) {
        if (s[i] == '%' && i + 2 < n &&
            isxdigit((unsigned char)s[i+1]) &&
            isxdigit((unsigned char)s[i+2])) {
            char hex[3] = { s[i+1], s[i+2], '\0' };
            out[w++] = (char)(unsigned char)strtoul(hex, NULL, 16);
            i += 3;
        } else if (s[i] == '+') {
            out[w++] = ' '; i++;
        } else {
            out[w++] = s[i++];
        }
    }
    out[w] = '\0';
    return out;
}

/* Percent-encode a string for use in URLs. Caller frees the result. */
static char* http_url_encode_str(const char* s) {
    size_t n = strlen(s);
    char* out = (char*)malloc(n * 3 + 1);  /* worst case: every byte → %XX */
    if (!out) return NULL;
    size_t w = 0;
    static const char safe[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.~";
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (strchr(safe, (char)c)) {
            out[w++] = (char)c;
        } else {
            out[w++] = '%';
            out[w++] = http_hex_char((unsigned char)(c >> 4));
            out[w++] = http_hex_char((unsigned char)(c & 0x0F));
        }
    }
    out[w] = '\0';
    return out;
}

/* ── SPECTRA-callable URL / query helpers ─────────────────────────────────── */

/* http.url_decode(s) → str */
NATIVE(http_url_decode) {
    CHECK_ARGC(http.url_decode, 1);
    if (args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "http.url_decode: argument must be a string");
        return NULL;
    }
    const char* s = args[0]->as.string;
    char* out = http_url_decode_str(s, strlen(s));
    if (!out) { interp_error(interp, 0, "http.url_decode: out of memory"); return NULL; }
    return val_str_own(out);
}

/* http.url_encode(s) → str */
NATIVE(http_url_encode) {
    CHECK_ARGC(http.url_encode, 1);
    if (args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "http.url_encode: argument must be a string");
        return NULL;
    }
    char* out = http_url_encode_str(args[0]->as.string);
    if (!out) { interp_error(interp, 0, "http.url_encode: out of memory"); return NULL; }
    return val_str_own(out);
}

/* http.query_parse("a=1&b=hello%20world") → { "a":"1", "b":"hello world" }
 * Keys and values are both percent-decoded. */
NATIVE(http_query_parse) {
    CHECK_ARGC(http.query_parse, 1);
    if (args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "http.query_parse: argument must be a string");
        return NULL;
    }
    const char* qs = args[0]->as.string;
    Value* map = val_map_new();
    while (qs && *qs) {
        /* find end of this pair */
        const char* amp = strchr(qs, '&');
        size_t plen = amp ? (size_t)(amp - qs) : strlen(qs);
        /* split on '=' */
        const char* eq = (const char*)memchr(qs, '=', plen);
        size_t klen = eq ? (size_t)(eq - qs) : plen;
        size_t vlen = eq ? (plen - klen - 1) : 0;
        char* k = http_url_decode_str(qs, klen);
        char* v = eq ? http_url_decode_str(eq + 1, vlen) : strdup("");
        if (k && v && k[0]) {
            Value* vv = val_str_own(v); v = NULL;
            val_map_set_own(map, k, vv);
        }
        free(k); free(v);
        qs = amp ? amp + 1 : NULL;
    }
    return map;
}

/* ── Parse a raw HTTP request buffer into a SPECTRA map ───────────────────── */

static Value* http_srv_parse_request(const char* buf, size_t buf_len,
                                     const char* remote_addr) {
    Value* req = val_map_new();
    val_map_set_own(req, "method",       val_str(""));
    val_map_set_own(req, "path",         val_str(""));
    val_map_set_own(req, "query_string", val_str(""));
    val_map_set_own(req, "headers",      val_map_new());
    val_map_set_own(req, "body",         val_str(""));
    val_map_set_own(req, "remote_addr",  val_str(remote_addr ? remote_addr : ""));

    if (!buf || buf_len == 0) return req;

    /* Locate end of headers — accept both CRLF and bare-LF clients.
     * Bug fixed: old code only searched for \r\n\r\n here, so bare-LF
     * requests (whose recv side accepted \n\n) always had body_off = buf_len
     * and body_len = 0, silently discarding every POST body. */
    const char* hdr_end4 = strstr(buf, "\r\n\r\n");
    const char* hdr_end2 = strstr(buf, "\n\n");
    const char* hdr_end  = NULL;
    size_t      sep_len  = 0;
    if (hdr_end4 && (!hdr_end2 || hdr_end4 <= hdr_end2)) {
        hdr_end = hdr_end4; sep_len = 4;
    } else if (hdr_end2) {
        hdr_end = hdr_end2; sep_len = 2;
    }
    size_t hdr_len  = hdr_end ? (size_t)(hdr_end - buf) : buf_len;
    size_t body_off = hdr_end ? (size_t)(hdr_end - buf) + sep_len : buf_len;
    const char* body_start = (body_off < buf_len) ? buf + body_off : NULL;
    size_t body_len = (body_off < buf_len) ? buf_len - body_off : 0;

    /* Copy header block; strip \r so values have no trailing space.
     * Bug fixed: old code replaced \r with ' ' (space), leaving a spurious
     * trailing space on every header value — breaking exact-match comparisons
     * like content-type == "application/json". */
    char* hdr = (char*)malloc(hdr_len + 1);
    if (!hdr) { return req; }
    size_t hw = 0;
    for (size_t i = 0; i < hdr_len; i++) {
        if (buf[i] != '\r') hdr[hw++] = buf[i];
    }
    hdr[hw] = '\0';
    /* hw is now the compacted header length (no \r bytes) */

    /* First line: METHOD PATH HTTP/x.y */
    char* nl = strchr(hdr, '\n');
    if (nl) *nl = '\0';
    {
        char* sp1 = strchr(hdr, ' ');
        if (sp1) {
            *sp1 = '\0';
            val_map_set_own(req, "method", val_str(hdr));
            char* full_path = sp1 + 1;
            char* sp2 = strchr(full_path, ' ');
            if (sp2) *sp2 = '\0';
            /* Split path from query string on '?' */
            char* qmark = strchr(full_path, '?');
            if (qmark) {
                *qmark = '\0';
                val_map_set_own(req, "path",         val_str(full_path));
                val_map_set_own(req, "query_string", val_str(qmark + 1));
            } else {
                val_map_set_own(req, "path", val_str(full_path));
            }
        }
        if (nl) *nl = '\n';  /* restore */
    }

    /* Header lines: "Key: Value"
     * Bug fixed: old code did `if (end) *end = '\0'` — if the last header
     * line had no trailing \n (possible when hdr ends exactly at \r\n), end
     * was NULL and val_start was not NUL-terminated, so val_str read past the
     * header value into whatever bytes followed in the malloc'd buffer.
     * Fix: always NUL-terminate at either the \n or at hdr[hw]. */
    Value* hdrs = val_map_new();
    char* line = nl ? nl + 1 : NULL;
    while (line && *line) {
        char* end = strchr(line, '\n');
        /* NUL-terminate this line — at the \n if present, else at buffer end */
        char saved = '\0';
        if (end) {
            saved = *end;
            *end = '\0';
        }
        /* trim trailing whitespace left after stripping \r */
        size_t llen = strlen(line);
        while (llen > 0 && (line[llen-1] == ' ' || line[llen-1] == '\t')) line[--llen] = '\0';

        char* colon = strchr(line, ':');
        if (colon) {
            *colon = '\0';
            /* lowercase key */
            for (char* p = line; *p; p++) *p = (char)tolower((unsigned char)*p);
            /* trim leading spaces from value */
            char* val_start = colon + 1;
            while (*val_start == ' ' || *val_start == '\t') val_start++;
            if (line[0]) val_map_set_own(hdrs, line, val_str(val_start));
            *colon = ':';
        }
        if (end) { *end = saved; line = end + 1; } else break;
    }
    free(hdr);
    val_map_set_own(req, "headers", hdrs);

    /* Body */
    if (body_start && body_len > 0) {
        char* body_copy = (char*)malloc(body_len + 1);
        if (body_copy) {
            memcpy(body_copy, body_start, body_len);
            body_copy[body_len] = '\0';
            val_map_set_own(req, "body", val_str_own(body_copy));
        }
    }

    return req;
}

/* ── Status code reason phrase ────────────────────────────────────────────── */
static const char* http_reason(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 503: return "Service Unavailable";
        default:  return "Unknown";
    }
}

/* ── Send all bytes reliably (loop around partial writes) ─────────────────── */
static int http_srv_send_all(SOCKET fd, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(fd, data + sent, (int)(len - sent), 0);
        if (n <= 0) return 0;
        sent += (size_t)n;
    }
    return 1;
}

/* ── Build HTTP wire response and send it ─────────────────────────────────── */
static void http_srv_respond(SOCKET fd, Value* resp) {
    /* Extract fields with defaults */
    int status = 200;
    const char* body = "";
    const char* ct   = "text/plain";
    size_t body_len  = 0;
    char* body_alloc = NULL;

    if (resp && resp->type == VAL_MAP) {
        Value* sv = val_map_get(resp, "status");
        Value* bv = val_map_get(resp, "body");
        Value* cv = val_map_get(resp, "content_type");
        if (sv && sv->type == VAL_INT)   status = (int)sv->as.integer;
        if (sv && sv->type == VAL_FLOAT) status = (int)sv->as.number;
        if (bv && bv->type == VAL_STR && bv->as.string) {
            body = bv->as.string;
        } else if (bv) {
            body_alloc = val_to_string(bv);
            body = body_alloc ? body_alloc : "";
        }
        if (cv && cv->type == VAL_STR && cv->as.string) ct = cv->as.string;
    }
    body_len = strlen(body);

    /* Build the full wire response (headers + body) in one allocation so
     * a single send() delivers it atomically to the client.
     *
     * Bug fixed: old code used char hdr_buf[512]. A handler returning a long
     * content_type (> ~450 chars) caused snprintf to return >= 512, the guard
     * set hdr_len = 0, and the wire buffer contained only the raw body bytes
     * with no HTTP status line or headers at all.  Now we compute the needed
     * header size first with snprintf(NULL,0,...), then malloc exactly. */
    int hdr_needed = snprintf(NULL, 0,
        "HTTP/1.0 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "\r\n",
        status, http_reason(status), ct, body_len);
    if (hdr_needed < 0) hdr_needed = 0;

    size_t total = (size_t)hdr_needed + body_len;
    char* wire = (char*)malloc(total + 1);
    if (wire) {
        if (hdr_needed > 0)
            snprintf(wire, (size_t)hdr_needed + 1,
                "HTTP/1.0 %d %s\r\n"
                "Content-Type: %s\r\n"
                "Content-Length: %zu\r\n"
                "Connection: close\r\n"
                "\r\n",
                status, http_reason(status), ct, body_len);
        if (body_len > 0) memcpy(wire + hdr_needed, body, body_len);
        wire[total] = '\0';
        http_srv_send_all(fd, wire, total);
        free(wire);
    }
    free(body_alloc);
}

/* ── Accept one connection, dispatch to handler, respond, close ───────────── */
static Value* http_srv_handle_one(Interpreter* interp, SOCKET srv,
                                  Value* handler) {
    struct sockaddr_in cli_addr;
    int addrlen = sizeof(cli_addr);
    SOCKET cli = accept(srv, (struct sockaddr*)&cli_addr, &addrlen);
    if (cli == INVALID_SOCKET) return val_null();

    /* Set 30-second timeout on the client socket */
#ifdef _WIN32
    DWORD tms = 600000;
    setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tms, sizeof(tms));
    setsockopt(cli, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tms, sizeof(tms));
#else
    struct timeval tv = { 30, 0 };
    setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cli, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif

    char remote_str[64];
    snprintf(remote_str, sizeof(remote_str), "%s:%d",
             inet_ntoa(cli_addr.sin_addr), ntohs(cli_addr.sin_port));

    size_t raw_len = 0;
    char* raw = http_srv_recv_request(cli, &raw_len);
    Value* req = http_srv_parse_request(raw, raw_len, remote_str);
    free(raw);

    /* Call the SPECTRA handler.
     *
     * Bugs fixed:
     * (a) SIG_BREAK / SIG_CONTINUE: call_func only clears SIG_RETURN; a
     *     handler with a stray bare `break` left signal=SIG_BREAK, which the
     *     serve loop saw as != SIG_NONE and exited the server.  Clear all
     *     non-ERROR signals after a handler call.
     * (b) NULL resp without SIG_ERROR: call_func can return NULL without
     *     setting SIG_ERROR (e.g. stack overflow clears the signal mid-unwind).
     *     Old code left resp=NULL; http_srv_respond(NULL) sent a spurious
     *     "200 OK" with empty body.  Now any NULL return → 500. */
    Value* resp = NULL;
    if (handler && (handler->type == VAL_FUNC || handler->type == VAL_NATIVE)) {
        resp = call_func(interp, handler, &req, 1, 0);
        /* Clear any non-NONE signal from the handler so the serve loop
         * continues.  SIG_ERROR gets a 500; others (BREAK/CONTINUE/RETURN)
         * are benign enough to suppress rather than killing the server. */
        if (interp->signal != SIG_NONE) {
            interp->signal = SIG_NONE;
        }
        if (!resp) {
            /* NULL return (from SIG_ERROR or other error path) → 500 */
            if (interp->return_val) { val_release(interp->return_val); interp->return_val = NULL; }
            resp = val_map_new();
            val_map_set_own(resp, "status", val_int(500));
            val_map_set_own(resp, "body",   val_str("Internal Server Error"));
            val_map_set_own(resp, "content_type", val_str("text/plain"));
        }
    } else {
        resp = val_map_new();
        val_map_set_own(resp, "status", val_int(501));
        val_map_set_own(resp, "body",   val_str("No handler"));
        val_map_set_own(resp, "content_type", val_str("text/plain"));
    }

    http_srv_respond(cli, resp);
    closesocket(cli);
    if (resp) val_release(resp);
    return req;  /* caller releases */
}

/* http.serve_once(port, handler) → request map
 * Opens the server socket, accepts EXACTLY one request, dispatches
 * to handler, returns the parsed request.  Closes the listening
 * socket before returning. */
NATIVE(http_serve_once) {
    CHECK_ARGC(http.serve_once, 2);
    http_srv_wsa_init();

    int port = ARG_INT(0);
    Value* handler = args[1];

    SOCKET srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv == INVALID_SOCKET) {
        interp_error(interp, 0, "http.serve_once: socket() failed"); return NULL;
    }
    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons((unsigned short)port);

    if (bind(srv, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        closesocket(srv);
        interp_error(interp, 0, "http.serve_once: bind() failed on port %d", port);
        return NULL;
    }
    listen(srv, 4);

    Value* req = http_srv_handle_one(interp, srv, handler);
    closesocket(srv);
    return req ? req : val_null();
}

/* http.serve(port, handler) → (never returns; Ctrl+C to stop)
 * Blocking accept loop.  Dispatches every incoming request to
 * handler and keeps going.  SO_REUSEADDR so restart is instant. */
NATIVE(http_serve) {
    CHECK_ARGC(http.serve, 2);
    http_srv_wsa_init();

    int port = ARG_INT(0);
    Value* handler = args[1];

    SOCKET srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv == INVALID_SOCKET) {
        interp_error(interp, 0, "http.serve: socket() failed"); return NULL;
    }
    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons((unsigned short)port);

    if (bind(srv, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        closesocket(srv);
        interp_error(interp, 0, "http.serve: bind() failed on port %d", port);
        return NULL;
    }
    listen(srv, 16);
    fprintf(stderr, "[http] listening on :%d (Ctrl+C to stop)\n", port);
    fflush(stderr);

    for (;;) {
        Value* req = http_srv_handle_one(interp, srv, handler);
        if (req) val_release(req);
        if (interp->signal != SIG_NONE) break;
    }
    closesocket(srv);
    return val_null();
}

static void modules_register_http_ns(Env* env) {
    /* client */
    env_define(env, "get",          val_native(mod_http_get_fn));
    env_define(env, "post",         val_native(mod_http_post_fn));
    cap_register(mod_http_get_fn,   "net");
    cap_register(mod_http_post_fn,  "net");
    /* server */
    env_define(env, "serve",        val_native(mod_http_serve));
    env_define(env, "serve_once",   val_native(mod_http_serve_once));
    cap_register(mod_http_serve,      "net");
    cap_register(mod_http_serve_once, "net");
    /* URL / query helpers */
    env_define(env, "url_decode",   val_native(mod_http_url_decode));
    env_define(env, "url_encode",   val_native(mod_http_url_encode));
    env_define(env, "query_parse",  val_native(mod_http_query_parse));
}

/* =========================================================
 * thread module — Windows threads with channel/mutex/sleep
 * ========================================================= */

#ifdef _WIN32

typedef struct {
    Value**           queue;
    int               head, tail, cap;
    CRITICAL_SECTION  cs;
    HANDLE            semaphore;
    int               closed;
} SpectChannel;

static void spect_channel_free(void* ptr) {
    SpectChannel* ch = (SpectChannel*)ptr;
    if (!ch) return;
    /* drain remaining values */
    while (ch->head != ch->tail) {
        val_release(ch->queue[ch->head]);
        ch->head = (ch->head + 1) % ch->cap;
    }
    free(ch->queue);
    DeleteCriticalSection(&ch->cs);
    CloseHandle(ch->semaphore);
    free(ch);
}

typedef struct {
    Value*        fn;
    Env*          globals;
} ThreadCtx;

static DWORD WINAPI spectra_thread_proc(LPVOID lpParam) {
    ThreadCtx* ctx = (ThreadCtx*)lpParam;
    /* Create a minimal interpreter using the shared globals */
    Interpreter* ti = (Interpreter*)calloc(1, sizeof(Interpreter));
    if (!ti) { val_release(ctx->fn); env_release(ctx->globals); free(ctx); return 0; }
    ti->globals         = env_retain(ctx->globals);
    ti->current_env     = ti->globals;
    ti->signal          = SIG_NONE;
    ti->return_val      = NULL;
    ti->call_depth      = 0;
    ti->spawn_depth     = 0;
    ti->sim_mode        = 0;
    ti->call_stack_top  = 0;
    ti->think_emit      = NULL;
    ti->drift_count     = 0;
    ti->when_nodes      = NULL;
    ti->when_count      = 0;
    ti->when_cap        = 0;
    ti->when_fired      = NULL;
    ti->test_mode       = 0;
    ti->tests_passed    = 0;
    ti->tests_failed    = 0;
    ti->on_change_count = 0;
    ti->object_count    = 0;
    ti->n_particles     = 50;

    /* call the function */
    if (ctx->fn->type == VAL_FUNC || ctx->fn->type == VAL_NATIVE) {
        extern Value* interp_eval(Interpreter* interp, ASTNode* expr);
        /* We call via call_func — but we only have interp_eval accessible.
         * Simplest: call the function as an expression via a fake ND_CALL.
         * Actually easier: dispatch directly */
        if (ctx->fn->type == VAL_NATIVE) {
            Value* r = ctx->fn->as.native(ti, NULL, 0);
            if (r) val_release(r);
        } else {
            /* call_func is static in interpreter.c, not accessible here.
             * Use a trick: store fn's body and execute it in our interpreter */
            ASTNode* fnode = ctx->fn->as.func.body;
            Env* call_env = env_new(ctx->globals);
            Env* saved = ti->current_env;
            ti->current_env = call_env;
            NodeList* body = &fnode->as.func_def.body;
            for (int i = 0; i < body->count; i++) {
                extern void interp_exec(Interpreter* interp, ASTNode* stmt);
                interp_exec(ti, body->items[i]);
                if (ti->signal != SIG_NONE) break;
            }
            ti->current_env = saved;
            env_release(call_env);
            if (ti->signal == SIG_RETURN) {
                if (ti->return_val) { val_release(ti->return_val); ti->return_val = NULL; }
                ti->signal = SIG_NONE;
            }
        }
    }

    val_release(ctx->fn);
    env_release(ctx->globals);
    free(ctx);
    /* free minimal interpreter */
    env_release(ti->globals);
    free(ti);
    return 0;
}

NATIVE(thread_channel) {
    (void)interp; (void)args; (void)argc;
    SpectChannel* ch = (SpectChannel*)calloc(1, sizeof(SpectChannel));
    if (!ch) { interp_error(interp, 0, "thread.channel: out of memory"); return NULL; }
    ch->cap  = 64;
    ch->head = ch->tail = 0;
    ch->queue = (Value**)calloc((size_t)ch->cap, sizeof(Value*));
    InitializeCriticalSection(&ch->cs);
    ch->semaphore = CreateSemaphoreA(NULL, 0, 100000, NULL);
    return val_userdata(ch, "channel", spect_channel_free);
}

NATIVE(thread_spawn) {
    CHECK_ARGC(thread.spawn, 1);
    Value* fn = args[0];
    if (fn->type != VAL_FUNC && fn->type != VAL_NATIVE) {
        interp_error(interp, 0, "thread.spawn: argument must be a function");
        return NULL;
    }
    ThreadCtx* ctx = (ThreadCtx*)malloc(sizeof(ThreadCtx));
    if (!ctx) { interp_error(interp, 0, "thread.spawn: out of memory"); return NULL; }
    ctx->fn      = val_retain(fn);
    ctx->globals = env_retain(interp->globals);

    HANDLE h = CreateThread(NULL, 0, spectra_thread_proc, ctx, 0, NULL);
    if (!h) {
        val_release(ctx->fn); env_release(ctx->globals); free(ctx);
        interp_error(interp, 0, "thread.spawn: CreateThread failed");
        return NULL;
    }
    return val_userdata(h, "thread_handle", NULL);
}

NATIVE(thread_join) {
    CHECK_ARGC(thread.join, 1);
    if (args[0]->type != VAL_USERDATA ||
        strcmp(args[0]->as.userdata.tag, "thread_handle") != 0) {
        interp_error(interp, 0, "thread.join: expected thread_handle");
        return NULL;
    }
    HANDLE h = (HANDLE)args[0]->as.userdata.ptr;
    if (h) WaitForSingleObject(h, INFINITE);
    return val_null();
}

/* ── Futures: real-threaded async with RESULT capture ──────────────────────
 * thread.future(fn) runs fn on a real OS thread and returns a "future" handle.
 * thread.await(fut) blocks until done and returns fn's return value.
 * Each worker gets its own Interpreter sharing globals (read-mostly). Safe for
 * independent computations; concurrent *writes* to shared values still race. */
typedef struct {
    HANDLE       thread;
    Value*       result;       /* retained fn return value; NULL until set */
    volatile int done;
} SpectFuture;

static void spect_future_free(void* p) {
    SpectFuture* fut = (SpectFuture*)p;
    if (!fut) return;
    if (fut->thread) { WaitForSingleObject(fut->thread, INFINITE); CloseHandle(fut->thread); }
    if (fut->result) val_release(fut->result);
    free(fut);
}

typedef struct {
    Value*       fn;
    Env*         globals;
    SpectFuture* fut;
} FutureCtx;

static DWORD WINAPI spectra_future_proc(LPVOID lpParam) {
    FutureCtx* ctx = (FutureCtx*)lpParam;
    Interpreter* ti = (Interpreter*)calloc(1, sizeof(Interpreter));
    if (!ti) { val_release(ctx->fn); env_release(ctx->globals); ctx->fut->done = 1; free(ctx); return 0; }
    ti->globals     = env_retain(ctx->globals);
    ti->current_env = ti->globals;
    ti->signal      = SIG_NONE;
    ti->n_particles = 50;
    /* remaining fields zeroed by calloc */

    Value* result = NULL;
    if (ctx->fn->type == VAL_NATIVE) {
        result = ctx->fn->as.native(ti, NULL, 0);
    } else if (ctx->fn->type == VAL_FUNC) {
        ASTNode* fnode = ctx->fn->as.func.body;
        Env* call_env = env_new(ctx->globals);
        ti->current_env = call_env;
        NodeList* body = &fnode->as.func_def.body;
        for (int i = 0; i < body->count; i++) {
            extern void interp_exec(Interpreter* interp, ASTNode* stmt);
            interp_exec(ti, body->items[i]);
            if (ti->signal != SIG_NONE) break;
        }
        if (ti->signal == SIG_RETURN && ti->return_val) {
            result = ti->return_val;   /* take ownership */
            ti->return_val = NULL;
        }
        ti->current_env = ti->globals;
        env_release(call_env);
    }
    ctx->fut->result = result ? result : val_null();
    ctx->fut->done = 1;

    val_release(ctx->fn);
    env_release(ctx->globals);
    env_release(ti->globals);
    free(ti);
    free(ctx);
    return 0;
}

NATIVE(thread_future) {
    CHECK_ARGC(thread.future, 1);
    Value* fn = args[0];
    if (fn->type != VAL_FUNC && fn->type != VAL_NATIVE) {
        interp_error(interp, 0, "thread.future: argument must be a function");
        return NULL;
    }
    SpectFuture* fut = (SpectFuture*)calloc(1, sizeof(SpectFuture));
    if (!fut) { interp_error(interp, 0, "thread.future: out of memory"); return NULL; }
    FutureCtx* ctx = (FutureCtx*)malloc(sizeof(FutureCtx));
    if (!ctx) { free(fut); interp_error(interp, 0, "out of memory"); return NULL; }
    ctx->fn      = val_retain(fn);
    ctx->globals = env_retain(interp->globals);
    ctx->fut     = fut;
    fut->thread = CreateThread(NULL, 0, spectra_future_proc, ctx, 0, NULL);
    if (!fut->thread) {
        val_release(ctx->fn); env_release(ctx->globals); free(ctx); free(fut);
        interp_error(interp, 0, "thread.future: CreateThread failed");
        return NULL;
    }
    return val_userdata(fut, "future", spect_future_free);
}

NATIVE(thread_await) {
    CHECK_ARGC(thread.await, 1);
    if (args[0]->type != VAL_USERDATA ||
        strcmp(args[0]->as.userdata.tag, "future") != 0) {
        /* await of a non-future is a harmless eager passthrough */
        return val_retain(args[0]);
    }
    SpectFuture* fut = (SpectFuture*)args[0]->as.userdata.ptr;
    if (fut->thread) {
        WaitForSingleObject(fut->thread, INFINITE);
        CloseHandle(fut->thread);
        fut->thread = NULL;
    }
    return fut->result ? val_retain(fut->result) : val_null();
}

/* ── Channel send / recv / close / done ──────────────────────────────────── */
static SpectChannel* as_channel(Value* v) {
    if (v && v->type == VAL_USERDATA && strcmp(v->as.userdata.tag, "channel") == 0)
        return (SpectChannel*)v->as.userdata.ptr;
    return NULL;
}

NATIVE(thread_send) {
    CHECK_ARGC(thread.send, 2);
    SpectChannel* ch = as_channel(args[0]);
    if (!ch) { interp_error(interp, 0, "thread.send: first arg must be a channel"); return NULL; }
    EnterCriticalSection(&ch->cs);
    int count = (ch->tail - ch->head + ch->cap) % ch->cap;
    if (count >= ch->cap - 1) {            /* grow ring buffer */
        int newcap = ch->cap * 2;
        Value** nq = (Value**)calloc((size_t)newcap, sizeof(Value*));
        int n = 0;
        for (int i = ch->head; i != ch->tail; i = (i + 1) % ch->cap) nq[n++] = ch->queue[i];
        free(ch->queue);
        ch->queue = nq; ch->head = 0; ch->tail = n; ch->cap = newcap;
    }
    ch->queue[ch->tail] = val_retain(args[1]);
    ch->tail = (ch->tail + 1) % ch->cap;
    LeaveCriticalSection(&ch->cs);
    ReleaseSemaphore(ch->semaphore, 1, NULL);
    return val_null();
}

/* Blocking receive — returns the next value, or null if the channel is closed
 * and drained (the caller/async-for uses thread.done to detect termination). */
Value* spectra_channel_recv(Value* chv) {
    SpectChannel* ch = as_channel(chv);
    if (!ch) return val_null();
    for (;;) {
        WaitForSingleObject(ch->semaphore, INFINITE);
        EnterCriticalSection(&ch->cs);
        if (ch->head != ch->tail) {
            Value* v = ch->queue[ch->head];
            ch->queue[ch->head] = NULL;
            ch->head = (ch->head + 1) % ch->cap;
            LeaveCriticalSection(&ch->cs);
            return v;                       /* ownership to caller */
        }
        int closed = ch->closed;
        LeaveCriticalSection(&ch->cs);
        if (closed) return val_null();      /* drained + closed */
        /* spurious wake (e.g. another consumer took it) — loop */
    }
}
int spectra_channel_done(Value* chv) {
    SpectChannel* ch = as_channel(chv);
    if (!ch) return 1;
    EnterCriticalSection(&ch->cs);
    int done = ch->closed && (ch->head == ch->tail);
    LeaveCriticalSection(&ch->cs);
    return done;
}

NATIVE(thread_recv) {
    CHECK_ARGC(thread.recv, 1);
    if (!as_channel(args[0])) { interp_error(interp, 0, "thread.recv: arg must be a channel"); return NULL; }
    return spectra_channel_recv(args[0]);
}
NATIVE(thread_close) {
    CHECK_ARGC(thread.close, 1);
    SpectChannel* ch = as_channel(args[0]);
    if (!ch) return val_null();
    EnterCriticalSection(&ch->cs);
    ch->closed = 1;
    LeaveCriticalSection(&ch->cs);
    ReleaseSemaphore(ch->semaphore, 1, NULL);  /* wake any waiting recv */
    return val_null();
}
NATIVE(thread_done) {
    CHECK_ARGC(thread.done, 1);
    return val_bool(spectra_channel_done(args[0]));
}

NATIVE(thread_mutex) {
    (void)interp; (void)args; (void)argc;
    CRITICAL_SECTION* cs = (CRITICAL_SECTION*)malloc(sizeof(CRITICAL_SECTION));
    if (!cs) { interp_error(interp, 0, "thread.mutex: out of memory"); return NULL; }
    InitializeCriticalSection(cs);
    return val_userdata(cs, "mutex", NULL);
}

NATIVE(thread_lock) {
    CHECK_ARGC(thread.lock, 1);
    if (args[0]->type == VAL_USERDATA && strcmp(args[0]->as.userdata.tag, "mutex") == 0) {
        EnterCriticalSection((CRITICAL_SECTION*)args[0]->as.userdata.ptr);
    }
    return val_null();
}

NATIVE(thread_unlock) {
    CHECK_ARGC(thread.unlock, 1);
    if (args[0]->type == VAL_USERDATA && strcmp(args[0]->as.userdata.tag, "mutex") == 0) {
        LeaveCriticalSection((CRITICAL_SECTION*)args[0]->as.userdata.ptr);
    }
    return val_null();
}

NATIVE(thread_sleep_fn) {
    CHECK_ARGC(thread.sleep, 1);
    int ms = ARG_INT(0);
    if (ms < 0) ms = 0;
    Sleep((DWORD)ms);
    return val_null();
}

#else /* non-Windows stubs */

NATIVE(thread_channel) {
    (void)args; (void)argc;
    return val_map_new();
}
NATIVE(thread_spawn) {
    CHECK_ARGC(thread.spawn, 1);
    /* synchronous execution on non-Windows */
    Value* fn = args[0];
    if (fn->type == VAL_FUNC) {
        ASTNode* fnode = fn->as.func.body;
        Env* call_env = env_new(interp->globals);
        Env* saved = interp->current_env;
        interp->current_env = call_env;
        NodeList* body = &fnode->as.func_def.body;
        for (int i = 0; i < body->count; i++) {
            interp_exec(interp, body->items[i]);
            if (interp->signal != SIG_NONE) break;
        }
        interp->current_env = saved;
        env_release(call_env);
        if (interp->signal == SIG_RETURN) { val_release(interp->return_val); interp->return_val = NULL; interp->signal = SIG_NONE; }
    }
    return val_null();
}
NATIVE(thread_join)    { (void)args; (void)argc; return val_null(); }
/* Non-Windows: no real threads yet — future/await/channel are stubs. */
NATIVE(thread_future)  { (void)interp; (void)argc; return val_retain(args[0]); }
NATIVE(thread_await)   { (void)interp; (void)argc; return val_retain(args[0]); }
NATIVE(thread_send)    { (void)interp; (void)args; (void)argc; return val_null(); }
NATIVE(thread_recv)    { (void)interp; (void)args; (void)argc; return val_null(); }
NATIVE(thread_close)   { (void)interp; (void)args; (void)argc; return val_null(); }
NATIVE(thread_done)    { (void)interp; (void)args; (void)argc; return val_bool(1); }
Value* spectra_channel_recv(Value* chv) { (void)chv; return val_null(); }
int    spectra_channel_done(Value* chv) { (void)chv; return 1; }
NATIVE(thread_mutex)   { (void)args; (void)argc; return val_map_new(); }
NATIVE(thread_lock)    { (void)args; (void)argc; return val_null(); }
NATIVE(thread_unlock)  { (void)args; (void)argc; return val_null(); }
NATIVE(thread_sleep_fn) {
    (void)interp; (void)args; (void)argc;
    return val_null();
}

#endif /* _WIN32 */

/* Channel send/recv methods are dispatched via eval_method_call in interpreter.c */

/* =========================================================
 * thread: barrier and wave_pool additions
 * ========================================================= */

#ifdef _WIN32
/*
 * Reusable barrier using a semaphore.
 *
 * Each non-last thread waits on the semaphore. The last thread to arrive
 * resets the arrival counter and releases (total-1) slots, waking all
 * waiters. Because arrived is reset under the CS before any thread is
 * released, the barrier is safe to reuse immediately after all threads
 * pass through.
 */
typedef struct {
    CRITICAL_SECTION cs;
    HANDLE           semaphore;   /* counting semaphore; never a manual-reset event */
    int              total;
    volatile int     arrived;
} SpectBarrier;

static void spect_barrier_free(void* p) {
    SpectBarrier* b = (SpectBarrier*)p;
    DeleteCriticalSection(&b->cs);
    CloseHandle(b->semaphore);
    free(b);
}

NATIVE(thread_barrier) {
    CHECK_ARGC(thread.barrier, 1);
    int n = ARG_INT(0);
    if (n < 1) n = 1;
    SpectBarrier* b = (SpectBarrier*)calloc(1, sizeof(SpectBarrier));
    if (!b) { interp_error(interp, 0, "thread.barrier: out of memory"); return NULL; }
    InitializeCriticalSection(&b->cs);
    /* WARN-3 fix: check CreateSemaphoreA return value */
    b->semaphore = CreateSemaphoreA(NULL, 0, n, NULL);
    if (!b->semaphore) {
        DeleteCriticalSection(&b->cs);
        free(b);
        interp_error(interp, 0, "thread.barrier: CreateSemaphore failed");
        return NULL;
    }
    b->total   = n;
    b->arrived = 0;
    return val_userdata(b, "barrier", spect_barrier_free);
}

NATIVE(thread_barrier_wait) {
    CHECK_ARGC(thread.barrier_wait, 1);
    if (args[0]->type != VAL_USERDATA ||
        strcmp(args[0]->as.userdata.tag, "barrier") != 0) {
        interp_error(interp, 0, "thread.barrier_wait: expected barrier");
        return NULL;
    }
    SpectBarrier* b = (SpectBarrier*)args[0]->as.userdata.ptr;
    EnterCriticalSection(&b->cs);
    b->arrived++;
    int all = (b->arrived >= b->total);
    /* LOGIC-1 fix: reset arrived under the lock so barrier is reusable */
    if (all) b->arrived = 0;
    LeaveCriticalSection(&b->cs);
    if (all) {
        /* Last thread — wake all (total-1) waiters via semaphore */
        if (b->total > 1)
            ReleaseSemaphore(b->semaphore, b->total - 1, NULL);
    } else {
        WaitForSingleObject(b->semaphore, INFINITE);
    }
    return val_null();
}

/* wave_pool(n, func) — run func(state) for each wave state 0..n-1 in parallel */
typedef struct { int state; Value* fn; Env* globals; } WavePoolCtx2;

static DWORD WINAPI wave_pool_proc2(LPVOID arg) {
    WavePoolCtx2* ctx = (WavePoolCtx2*)arg;

    extern Interpreter* interp_new(void);
    Interpreter* ti = interp_new();
    if (!ti) {
        val_release(ctx->fn);
        env_release(ctx->globals);
        free(ctx);
        return 1;
    }
    /* Replace fresh globals with caller's shared env */
    env_release(ti->globals);
    ti->globals     = env_retain(ctx->globals);
    ti->current_env = ti->globals;

    /* Call fn(state) */
    Value* sv = val_int((int64_t)ctx->state);
    if (ctx->fn->type == VAL_NATIVE) {
        Value* r = ctx->fn->as.native(ti, &sv, 1);
        if (r) val_release(r);
    } else if (ctx->fn->type == VAL_FUNC) {
        ASTNode* fnode = ctx->fn->as.func.body;
        Env* call_env = env_new(ti->globals);
        if (fnode->as.func_def.params.count >= 1)
            env_define(call_env, fnode->as.func_def.params.items[0]->as.param.name, sv);
        Env* saved_env = ti->current_env;
        ti->current_env = call_env;
        extern void interp_exec(Interpreter*, ASTNode*);
        for (int i = 0; i < fnode->as.func_def.body.count; i++) {
            interp_exec(ti, fnode->as.func_def.body.items[i]);
            if (ti->signal != SIG_NONE) break;
        }
        ti->current_env = saved_env;
        env_release(call_env);
        if (ti->signal == SIG_RETURN) {
            if (ti->return_val) { val_release(ti->return_val); ti->return_val = NULL; }
            ti->signal = SIG_NONE;
        }
    }
    val_release(sv);

    /* Release ctx's retained references */
    val_release(ctx->fn);
    env_release(ctx->globals);
    free(ctx);

    extern void interp_free(Interpreter*);
    interp_free(ti);
    return 0;
}

NATIVE(thread_wave_pool) {
    CHECK_ARGC(thread.wave_pool, 2);
    int n = ARG_INT(0);
    if (n < 1) n = 1;
    if (n > 10) n = 10;
    Value* fn = args[1];
    if (fn->type != VAL_FUNC && fn->type != VAL_NATIVE) {
        interp_error(interp, 0, "thread.wave_pool: second arg must be a function");
        return NULL;
    }
    /* CRASH-3 fix: zero-initialise so unset slots are NULL, not garbage */
    HANDLE handles[10] = {0};
    for (int s = 0; s < n; s++) {
        WavePoolCtx2* ctx = (WavePoolCtx2*)malloc(sizeof(WavePoolCtx2));
        if (!ctx) continue;   /* handles[s] stays NULL (zero-initialised above) */
        ctx->state   = s;
        ctx->fn      = val_retain(fn);
        ctx->globals = env_retain(interp->globals);
        handles[s] = CreateThread(NULL, 0, wave_pool_proc2, ctx, 0, NULL);
        if (!handles[s]) {
            val_release(ctx->fn); env_release(ctx->globals); free(ctx);
            /* handles[s] stays NULL — second loop skips it correctly */
        }
    }
    for (int s = 0; s < n; s++) {
        if (handles[s]) { WaitForSingleObject(handles[s], INFINITE); CloseHandle(handles[s]); }
    }
    return val_null();
}
#else
/* POSIX / non-Windows stubs */
NATIVE(thread_barrier) {
    (void)argc;
    /* Allocate a trivial 1-byte placeholder so free() is valid */
    void* p = malloc(1);
    if (!p) { interp_error(interp, 0, "thread.barrier: out of memory"); return NULL; }
    return val_userdata(p, "barrier", free);
}
NATIVE(thread_barrier_wait) { (void)interp; (void)args; (void)argc; return val_null(); }

/* LOGIC-11 fix: handle VAL_FUNC (not just VAL_NATIVE) on non-Windows */
NATIVE(thread_wave_pool) {
    CHECK_ARGC(thread.wave_pool, 2);
    int n = ARG_INT(0);
    if (n < 1) n = 1;
    if (n > 10) n = 10;
    Value* fn = args[1];
    for (int s = 0; s < n; s++) {
        if (fn->type == VAL_NATIVE) {
            Value* sv = val_int((int64_t)s);
            Value* r = fn->as.native(interp, &sv, 1);
            val_release(sv);
            if (r) val_release(r);
        } else if (fn->type == VAL_FUNC) {
            ASTNode* fnode = fn->as.func.body;
            Env* call_env = env_new(interp->globals);
            if (fnode->as.func_def.params.count >= 1) {
                Value* sv = val_int((int64_t)s);
                env_define(call_env, fnode->as.func_def.params.items[0]->as.param.name, sv);
                val_release(sv);
            }
            Env* saved = interp->current_env;
            interp->current_env = call_env;
            extern void interp_exec(Interpreter*, ASTNode*);
            for (int i = 0; i < fnode->as.func_def.body.count; i++) {
                interp_exec(interp, fnode->as.func_def.body.items[i]);
                if (interp->signal != SIG_NONE) break;
            }
            interp->current_env = saved;
            env_release(call_env);
            if (interp->signal == SIG_RETURN) {
                if (interp->return_val) { val_release(interp->return_val); interp->return_val = NULL; }
                interp->signal = SIG_NONE;
            }
        }
    }
    return val_null();
}
#endif /* _WIN32 */

static void modules_register_thread_ns(Env* env) {
    env_define(env, "channel",      val_native(mod_thread_channel));
    env_define(env, "send",         val_native(mod_thread_send));
    env_define(env, "recv",         val_native(mod_thread_recv));
    env_define(env, "close",        val_native(mod_thread_close));
    env_define(env, "done",         val_native(mod_thread_done));
    env_define(env, "spawn",        val_native(mod_thread_spawn));
    env_define(env, "join",         val_native(mod_thread_join));
    env_define(env, "future",       val_native(mod_thread_future));
    env_define(env, "await",        val_native(mod_thread_await));
    env_define(env, "mutex",        val_native(mod_thread_mutex));
    env_define(env, "lock",         val_native(mod_thread_lock));
    env_define(env, "unlock",       val_native(mod_thread_unlock));
    env_define(env, "sleep",        val_native(mod_thread_sleep_fn));
    env_define(env, "barrier",      val_native(mod_thread_barrier));
    env_define(env, "barrier_wait", val_native(mod_thread_barrier_wait));
    env_define(env, "wave_pool",    val_native(mod_thread_wave_pool));
}

static void modules_register_thread(Env* env) {
    modules_register_thread_ns(env);
}

/* ── profiler module ─────────────────────────────────────────────────────────
 *
 * Two complementary APIs:
 *
 *   Global on/off (original B.11):
 *     profiler.start()   -- reset all data, enable per-NodeKind timing
 *     profiler.stop()    -- disable, print full report to stdout
 *
 *   Named sections + @profile decorator (B.11b):
 *     profiler.begin("name")  -- start timing a named section/function
 *     profiler.end("name")    -- stop timing; accumulate into table
 *     profiler.reset()        -- clear named section data
 *     profiler.report()       -- {name: {calls, total_us, avg_us}, ...}
 *     profiler.print()        -- print section table to stdout
 *
 *   @profile decorator (built into call_func -- no import required):
 *     @profile
 *     func expensive(...): ...
 * ─────────────────────────────────────────────────────────────────────────── */

NATIVE(profiler_start) {
    (void)args; (void)argc;
    for (int i = 0; i < 128; i++) {
        interp->profile_total_us[i]   = 0;
        interp->profile_call_count[i] = 0;
    }
    interp->prof_section_count = 0;
    interp->profile_mode = 1;
    return val_null();
}

NATIVE(profiler_stop) {
    (void)args; (void)argc;
    interp->profile_mode = 0;
    interp_print_profile(interp);
    return val_null();
}

/* profiler.begin("name") -- open a named section. */
NATIVE(profiler_begin) {
    if (argc < 1 || args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "profiler.begin: expects a string name");
        return NULL;
    }
    ProfSection* s = profiler_find_or_create(interp, args[0]->as.string);
    if (!s) {
        interp_error(interp, 0, "profiler.begin: section table full (max %d)", PROF_SECTION_MAX);
        return NULL;
    }
    s->start_us = spectra_now_us();
    return val_null();
}

/* profiler.end("name") -- close the section; accumulate elapsed time. */
NATIVE(profiler_end) {
    if (argc < 1 || args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "profiler.end: expects a string name");
        return NULL;
    }
    const char* name = args[0]->as.string;
    ProfSection* s = NULL;
    for (int i = 0; i < interp->prof_section_count; i++) {
        if (strncmp(interp->prof_sections[i].name, name, 63) == 0) {
            s = &interp->prof_sections[i]; break;
        }
    }
    if (!s) s = profiler_find_or_create(interp, name);
    if (s && s->start_us != 0) {
        long long elapsed = spectra_now_us() - s->start_us;
        if (elapsed < 0) elapsed = 0;
        s->total_us   += elapsed;
        s->call_count += 1;
        s->start_us    = 0;
    }
    return val_null();
}

/* profiler.reset() -- clear all named section data. */
NATIVE(profiler_reset) {
    (void)args; (void)argc;
    interp->prof_section_count = 0;
    return val_null();
}

/* profiler.print() -- print the section table sorted by total time. */
NATIVE(profiler_print) {
    (void)args; (void)argc;
    int sn = interp->prof_section_count;
    if (sn == 0) { printf("(no profiler data)\n"); return val_null(); }
    int sidx[PROF_SECTION_MAX];
    for (int i = 0; i < sn; i++) sidx[i] = i;
    for (int i = 0; i < sn - 1; i++)
        for (int j = i + 1; j < sn; j++)
            if (interp->prof_sections[sidx[j]].total_us >
                interp->prof_sections[sidx[i]].total_us) {
                int tmp = sidx[i]; sidx[i] = sidx[j]; sidx[j] = tmp;
            }
    printf("\n--- SPECTRA profiler ---\n");
    printf("%-30s %8s %12s %10s\n", "Function / Section", "Calls", "Total(us)", "Avg(us)");
    printf("%-30s %8s %12s %10s\n",
           "------------------------------", "--------", "------------", "----------");
    for (int i = 0; i < sn; i++) {
        ProfSection* s = &interp->prof_sections[sidx[i]];
        long long avg = s->call_count > 0 ? s->total_us / s->call_count : 0LL;
        printf("%-30s %8d %12lld %10lld\n", s->name, s->call_count, s->total_us, avg);
    }
    printf("--------------------------------\n");
    return val_null();
}

/* profiler.report() -- return { "name": { "calls": N, "total_us": T, "avg_us": A }, ... } */
NATIVE(profiler_report) {
    (void)args; (void)argc;
    Value* result = val_map_new();
    for (int i = 0; i < interp->prof_section_count; i++) {
        ProfSection* s = &interp->prof_sections[i];
        Value* entry  = val_map_new();
        Value* vcalls = val_int((int64_t)s->call_count);
        Value* vtotal = val_int(s->total_us);
        Value* vavg   = val_int(s->call_count > 0 ? s->total_us / s->call_count : 0LL);
        val_map_set(entry, "calls",    vcalls);
        val_map_set(entry, "total_us", vtotal);
        val_map_set(entry, "avg_us",   vavg);
        val_release(vcalls); val_release(vtotal); val_release(vavg);
        val_map_set(result, s->name, entry);
        val_release(entry);
    }
    return result;
}

static void modules_register_profiler_ns(Env* env) {
    env_define(env, "start",  val_native(mod_profiler_start));
    env_define(env, "stop",   val_native(mod_profiler_stop));
    env_define(env, "begin",  val_native(mod_profiler_begin));
    env_define(env, "end",    val_native(mod_profiler_end));
    env_define(env, "reset",  val_native(mod_profiler_reset));
    env_define(env, "print",  val_native(mod_profiler_print));
    env_define(env, "report", val_native(mod_profiler_report));
}

/* =========================================================
 * spectra.tensor module
 * Bridges runtime/tensor.h C functions into SPECTRA code.
 *
 * Array (1D) functions:
 *   tensor.zeros(n)            → SpectArray of n zero Spectons
 *   tensor.ones(n)             → SpectArray of n fixed(1) Spectons
 *   tensor.fill(n, val)        → SpectArray filled with Specton val
 *   tensor.random_wave(n)      → SpectArray of n random Wave Spectons
 *   tensor.dot(a, b)           → Specton (dot product)
 *   tensor.add(a, b)           → SpectArray
 *   tensor.mul(a, b)           → SpectArray (element-wise)
 *   tensor.collapse_all(a)     → SpectArray collapsed to Fixed mode
 *   tensor.entropy_map(a)      → SpectArray of per-element entropies
 *   tensor.mean_entropy(a)     → float
 *   tensor.print(a)            → null (prints to stdout)
 *   tensor.shape(a)            → int (length)
 *
 * Matrix (2D) functions:
 *   tensor.mat_zeros(r,c)      → SpectMatrix
 *   tensor.mat_ones(r,c)       → SpectMatrix
 *   tensor.mat_fill(r,c,val)   → SpectMatrix
 *   tensor.mat_random(r,c)     → SpectMatrix of random Wave Spectons
 *   tensor.mat_identity(n)     → n×n identity SpectMatrix
 *   tensor.matmul(a,b)         → SpectMatrix (matrix multiply)
 *   tensor.transpose(m)        → SpectMatrix
 *   tensor.mat_add(a,b)        → SpectMatrix
 *   tensor.mat_mul(a,b)        → SpectMatrix (element-wise)
 *   tensor.mat_collapse(m)     → SpectMatrix collapsed
 *   tensor.mat_entropy(m)      → SpectMatrix entropy map
 *   tensor.row(m,r)            → SpectArray (row r)
 *   tensor.col(m,c)            → SpectArray (col c)
 *   tensor.mat_print(m)        → null
 * ========================================================= */

/* Helper: extract a Specton from an arbitrary Value.
 * Both int and float paths apply the (+10)%10 trick to handle negative values:
 * e.g. -3 % 10 == -3 in C99; (-3 + 10) % 10 == 7 — the correct digit. */
static Specton value_to_specton(Value* v) {
    if (v->type == VAL_SPECT) return v->as.spect;
    if (v->type == VAL_INT)   return spect_fixed((uint8_t)(((int)(v->as.integer % 10) + 10) % 10));
    /* LOGIC-4 fix: apply normalisation for negative floats too */
    if (v->type == VAL_FLOAT) return spect_fixed((uint8_t)(((int)v->as.number % 10 + 10) % 10));
    return spect_fixed(0);
}

/* ── 1D array constructors ── */
NATIVE(tensor_zeros) {
    CHECK_ARGC(tensor.zeros, 1);
    size_t n = (size_t)ARG_INT(0);
    SpectArray* a = sarray_zeros(n);
    return a ? val_array(a) : val_null();
}
NATIVE(tensor_ones) {
    CHECK_ARGC(tensor.ones, 1);
    size_t n = (size_t)ARG_INT(0);
    SpectArray* a = sarray_ones(n);
    return a ? val_array(a) : val_null();
}
NATIVE(tensor_fill) {
    CHECK_ARGC(tensor.fill, 2);
    size_t n = (size_t)ARG_INT(0);
    Specton sv = value_to_specton(args[1]);
    SpectArray* a = sarray_fill(n, sv);
    return a ? val_array(a) : val_null();
}
NATIVE(tensor_random_wave) {
    CHECK_ARGC(tensor.random_wave, 1);
    size_t n = (size_t)ARG_INT(0);
    SpectArray* a = sarray_random_wave(n);
    return a ? val_array(a) : val_null();
}

/* ── 1D array ops ── */
NATIVE(tensor_dot) {
    CHECK_ARGC(tensor.dot, 2);
    if (args[0]->type != VAL_ARRAY || args[1]->type != VAL_ARRAY) {
        interp_error(interp, 0, "tensor.dot: both args must be SpectArray");
        return NULL;
    }
    return val_spect(sarray_dot(args[0]->as.array, args[1]->as.array));
}
NATIVE(tensor_add) {
    CHECK_ARGC(tensor.add, 2);
    if (args[0]->type != VAL_ARRAY || args[1]->type != VAL_ARRAY) {
        interp_error(interp, 0, "tensor.add: both args must be SpectArray");
        return NULL;
    }
    SpectArray* r = sarray_add(args[0]->as.array, args[1]->as.array);
    return r ? val_array(r) : val_null();
}
NATIVE(tensor_mul) {
    CHECK_ARGC(tensor.mul, 2);
    if (args[0]->type != VAL_ARRAY || args[1]->type != VAL_ARRAY) {
        interp_error(interp, 0, "tensor.mul: both args must be SpectArray");
        return NULL;
    }
    SpectArray* r = sarray_mul(args[0]->as.array, args[1]->as.array);
    return r ? val_array(r) : val_null();
}
NATIVE(tensor_collapse_all) {
    CHECK_ARGC(tensor.collapse_all, 1);
    if (args[0]->type != VAL_ARRAY) {
        interp_error(interp, 0, "tensor.collapse_all: arg must be SpectArray");
        return NULL;
    }
    SpectArray* r = sarray_collapse_all(args[0]->as.array);
    return r ? val_array(r) : val_null();
}
NATIVE(tensor_entropy_map) {
    CHECK_ARGC(tensor.entropy_map, 1);
    if (args[0]->type != VAL_ARRAY) {
        interp_error(interp, 0, "tensor.entropy_map: arg must be SpectArray");
        return NULL;
    }
    SpectArray* r = sarray_entropy_map(args[0]->as.array);
    return r ? val_array(r) : val_null();
}
NATIVE(tensor_mean_entropy) {
    CHECK_ARGC(tensor.mean_entropy, 1);
    if (args[0]->type != VAL_ARRAY) {
        interp_error(interp, 0, "tensor.mean_entropy: arg must be SpectArray");
        return NULL;
    }
    return val_float((double)sarray_mean_entropy(args[0]->as.array));
}
NATIVE(tensor_print_arr) {
    CHECK_ARGC(tensor.print, 1);
    if (args[0]->type == VAL_ARRAY) sarray_print(args[0]->as.array);
    else if (args[0]->type == VAL_MATRIX) smat_print(args[0]->as.matrix);
    return val_null();
}
NATIVE(tensor_shape) {
    CHECK_ARGC(tensor.shape, 1);
    if (args[0]->type == VAL_ARRAY)
        return val_int((int64_t)args[0]->as.array->length);
    if (args[0]->type == VAL_MATRIX) {
        Value* lst = val_list_new();
        val_list_append_own(lst, val_int((int64_t)args[0]->as.matrix->rows));
        val_list_append_own(lst, val_int((int64_t)args[0]->as.matrix->cols));
        return lst;
    }
    return val_null();
}

/* ── 2D matrix constructors ── */
NATIVE(tensor_mat_zeros) {
    CHECK_ARGC(tensor.mat_zeros, 2);
    size_t r = (size_t)ARG_INT(0), c = (size_t)ARG_INT(1);
    SpectMatrix* m = smat_zeros(r, c);
    return m ? val_matrix(m) : val_null();
}
NATIVE(tensor_mat_ones) {
    CHECK_ARGC(tensor.mat_ones, 2);
    size_t r = (size_t)ARG_INT(0), c = (size_t)ARG_INT(1);
    SpectMatrix* m = smat_ones(r, c);
    return m ? val_matrix(m) : val_null();
}
NATIVE(tensor_mat_fill) {
    CHECK_ARGC(tensor.mat_fill, 3);
    size_t r = (size_t)ARG_INT(0), c = (size_t)ARG_INT(1);
    Specton sv = value_to_specton(args[2]);
    SpectMatrix* m = smat_fill(r, c, sv);
    return m ? val_matrix(m) : val_null();
}
NATIVE(tensor_mat_random) {
    CHECK_ARGC(tensor.mat_random, 2);
    size_t r = (size_t)ARG_INT(0), c = (size_t)ARG_INT(1);
    SpectMatrix* m = smat_random_wave(r, c);
    return m ? val_matrix(m) : val_null();
}
NATIVE(tensor_mat_identity) {
    CHECK_ARGC(tensor.mat_identity, 1);
    size_t n = (size_t)ARG_INT(0);
    SpectMatrix* m = smat_identity(n);
    return m ? val_matrix(m) : val_null();
}

/* ── 2D matrix ops ── */
NATIVE(tensor_matmul) {
    CHECK_ARGC(tensor.matmul, 2);
    if (args[0]->type != VAL_MATRIX || args[1]->type != VAL_MATRIX) {
        interp_error(interp, 0, "tensor.matmul: both args must be SpectMatrix");
        return NULL;
    }
    SpectMatrix* r = smat_matmul(args[0]->as.matrix, args[1]->as.matrix);
    if (!r) { interp_error(interp, 0, "tensor.matmul: dimension mismatch"); return NULL; }
    return val_matrix(r);
}
NATIVE(tensor_transpose) {
    CHECK_ARGC(tensor.transpose, 1);
    if (args[0]->type != VAL_MATRIX) {
        interp_error(interp, 0, "tensor.transpose: arg must be SpectMatrix");
        return NULL;
    }
    /* CRASH-5 fix: null-check before val_matrix */
    SpectMatrix* r = smat_transpose(args[0]->as.matrix);
    if (!r) { interp_error(interp, 0, "tensor.transpose: out of memory"); return NULL; }
    return val_matrix(r);
}
NATIVE(tensor_mat_add) {
    CHECK_ARGC(tensor.mat_add, 2);
    if (args[0]->type != VAL_MATRIX || args[1]->type != VAL_MATRIX) {
        interp_error(interp, 0, "tensor.mat_add: both args must be SpectMatrix");
        return NULL;
    }
    SpectMatrix* r = smat_add(args[0]->as.matrix, args[1]->as.matrix);
    return r ? val_matrix(r) : val_null();
}
NATIVE(tensor_mat_mul) {
    CHECK_ARGC(tensor.mat_mul, 2);
    if (args[0]->type != VAL_MATRIX || args[1]->type != VAL_MATRIX) {
        interp_error(interp, 0, "tensor.mat_mul: both args must be SpectMatrix");
        return NULL;
    }
    SpectMatrix* r = smat_mul(args[0]->as.matrix, args[1]->as.matrix);
    return r ? val_matrix(r) : val_null();
}
NATIVE(tensor_mat_collapse) {
    CHECK_ARGC(tensor.mat_collapse, 1);
    if (args[0]->type != VAL_MATRIX) {
        interp_error(interp, 0, "tensor.mat_collapse: arg must be SpectMatrix");
        return NULL;
    }
    /* CRASH-5 fix */
    SpectMatrix* r = smat_collapse_all(args[0]->as.matrix);
    if (!r) { interp_error(interp, 0, "tensor.mat_collapse: out of memory"); return NULL; }
    return val_matrix(r);
}
NATIVE(tensor_mat_entropy) {
    CHECK_ARGC(tensor.mat_entropy, 1);
    if (args[0]->type != VAL_MATRIX) {
        interp_error(interp, 0, "tensor.mat_entropy: arg must be SpectMatrix");
        return NULL;
    }
    /* CRASH-5 fix */
    SpectMatrix* r = smat_entropy_map(args[0]->as.matrix);
    if (!r) { interp_error(interp, 0, "tensor.mat_entropy: out of memory"); return NULL; }
    return val_matrix(r);
}
NATIVE(tensor_row) {
    CHECK_ARGC(tensor.row, 2);
    if (args[0]->type != VAL_MATRIX) {
        interp_error(interp, 0, "tensor.row: first arg must be SpectMatrix");
        return NULL;
    }
    SpectArray* r = smat_row(args[0]->as.matrix, (size_t)ARG_INT(1));
    return r ? val_array(r) : val_null();
}
NATIVE(tensor_col) {
    CHECK_ARGC(tensor.col, 2);
    if (args[0]->type != VAL_MATRIX) {
        interp_error(interp, 0, "tensor.col: first arg must be SpectMatrix");
        return NULL;
    }
    SpectArray* r = smat_col(args[0]->as.matrix, (size_t)ARG_INT(1));
    return r ? val_array(r) : val_null();
}

static void modules_register_tensor_ns(Env* env) {
    /* 1D */
    env_define(env, "zeros",        val_native(mod_tensor_zeros));
    env_define(env, "ones",         val_native(mod_tensor_ones));
    env_define(env, "fill",         val_native(mod_tensor_fill));
    env_define(env, "random_wave",  val_native(mod_tensor_random_wave));
    env_define(env, "dot",          val_native(mod_tensor_dot));
    env_define(env, "add",          val_native(mod_tensor_add));
    env_define(env, "mul",          val_native(mod_tensor_mul));
    env_define(env, "collapse_all", val_native(mod_tensor_collapse_all));
    env_define(env, "entropy_map",  val_native(mod_tensor_entropy_map));
    env_define(env, "mean_entropy", val_native(mod_tensor_mean_entropy));
    env_define(env, "print",        val_native(mod_tensor_print_arr));
    env_define(env, "shape",        val_native(mod_tensor_shape));
    /* 2D */
    env_define(env, "mat_zeros",    val_native(mod_tensor_mat_zeros));
    env_define(env, "mat_ones",     val_native(mod_tensor_mat_ones));
    env_define(env, "mat_fill",     val_native(mod_tensor_mat_fill));
    env_define(env, "mat_random",   val_native(mod_tensor_mat_random));
    env_define(env, "mat_identity", val_native(mod_tensor_mat_identity));
    env_define(env, "matmul",       val_native(mod_tensor_matmul));
    env_define(env, "transpose",    val_native(mod_tensor_transpose));
    env_define(env, "mat_add",      val_native(mod_tensor_mat_add));
    env_define(env, "mat_mul",      val_native(mod_tensor_mat_mul));
    env_define(env, "mat_collapse", val_native(mod_tensor_mat_collapse));
    env_define(env, "mat_entropy",  val_native(mod_tensor_mat_entropy));
    env_define(env, "row",          val_native(mod_tensor_row));
    env_define(env, "col",          val_native(mod_tensor_col));
    env_define(env, "mat_print",    val_native(mod_tensor_print_arr));
}

/* =========================================================
 * spectra.memory module
 * Arena, pool allocators and GC hint.
 *
 *   memory.arena(size_bytes)   → opaque arena handle
 *   memory.gc_collect()        → no-op in tree-walk mode
 *   memory.usage()             → estimated bytes (always 0 in interp)
 *   memory.alloc(n)            → SpectArray of n zero Spectons (convenience)
 * ========================================================= */

typedef struct {
    unsigned char* buf;
    size_t         cap;
    size_t         used;
} SpectArena;

static void spect_arena_free(void* p) {
    SpectArena* a = (SpectArena*)p;
    free(a->buf);
    free(a);
}

NATIVE(memory_arena) {
    CHECK_ARGC(memory.arena, 1);
    int n = ARG_INT(0);
    if (n < 0) n = 0;
    SpectArena* a = (SpectArena*)malloc(sizeof(SpectArena));
    if (!a) { interp_error(interp, 0, "memory.arena: out of memory"); return NULL; }
    a->buf  = (unsigned char*)calloc((size_t)n, 1);
    a->cap  = (size_t)n;
    a->used = 0;
    if (n > 0 && !a->buf) {
        free(a); interp_error(interp, 0, "memory.arena: out of memory"); return NULL;
    }
    return val_userdata(a, "arena", spect_arena_free);
}

NATIVE(memory_gc_collect) {
    (void)interp; (void)args; (void)argc;
    /* No-op in tree-walk interpreter — reference counting handles deallocation */
    printf("[memory] gc_collect: ref-counting is always on; no sweep needed\n");
    return val_null();
}

NATIVE(memory_usage) {
    (void)interp; (void)args; (void)argc;
    /* Would require instrumented allocator to track precisely; return 0 */
    return val_int(0);
}

NATIVE(memory_alloc) {
    CHECK_ARGC(memory.alloc, 1);
    size_t n = (size_t)ARG_INT(0);
    SpectArray* a = sarray_zeros(n);
    return a ? val_array(a) : val_null();
}

NATIVE(memory_arena_alloc) {
    /* arena.alloc(arena_handle, size) → bump-pointer inside arena */
    CHECK_ARGC(memory.arena_alloc, 2);
    if (args[0]->type != VAL_USERDATA ||
        strcmp(args[0]->as.userdata.tag, "arena") != 0) {
        interp_error(interp, 0, "memory.arena_alloc: first arg must be arena");
        return NULL;
    }
    SpectArena* a = (SpectArena*)args[0]->as.userdata.ptr;
    size_t sz = (size_t)ARG_INT(1);
    if (a->used + sz > a->cap) {
        interp_error(interp, 0, "memory.arena_alloc: arena exhausted");
        return NULL;
    }
    a->used += sz;
    /* Return pointer offset as int (not useful in interpreter, but signals success) */
    return val_int((int64_t)a->used - (int64_t)sz);
}

NATIVE(memory_arena_reset) {
    CHECK_ARGC(memory.arena_reset, 1);
    if (args[0]->type != VAL_USERDATA ||
        strcmp(args[0]->as.userdata.tag, "arena") != 0) {
        interp_error(interp, 0, "memory.arena_reset: expected arena");
        return NULL;
    }
    ((SpectArena*)args[0]->as.userdata.ptr)->used = 0;
    return val_null();
}

NATIVE(memory_pool) {
    /* pool(type_size, count) → allocates a block of count*type_size bytes */
    CHECK_ARGC(memory.pool, 2);
    /* WARN-2 fix: use size_t from the start and check for overflow before calloc */
    size_t type_sz = (size_t)ARG_INT(0);
    size_t count   = (size_t)ARG_INT(1);
    if (type_sz == 0 || count == 0) {
        interp_error(interp, 0, "memory.pool: size and count must be > 0");
        return NULL;
    }
    if (count > (size_t)0x7fffffff / type_sz) {
        interp_error(interp, 0, "memory.pool: allocation too large");
        return NULL;
    }
    void* buf = calloc(count, type_sz);
    if (!buf) { interp_error(interp, 0, "memory.pool: out of memory"); return NULL; }
    return val_userdata(buf, "pool", free);
}

static void modules_register_memory_ns(Env* env) {
    env_define(env, "arena",       val_native(mod_memory_arena));
    env_define(env, "gc_collect",  val_native(mod_memory_gc_collect));
    env_define(env, "usage",       val_native(mod_memory_usage));
    env_define(env, "alloc",       val_native(mod_memory_alloc));
    env_define(env, "arena_alloc", val_native(mod_memory_arena_alloc));
    env_define(env, "arena_reset", val_native(mod_memory_arena_reset));
    env_define(env, "pool",        val_native(mod_memory_pool));
}

/* =========================================================
 * datetime module — timestamps, formatting, arithmetic
 * =========================================================
 *   datetime.now()                     -> int (unix seconds)
 *   datetime.now_ms()                  -> int (unix milliseconds)
 *   datetime.format(ts, fmt)           -> str ("%Y-%m-%d %H:%M:%S" by default)
 *   datetime.parse(str, fmt)           -> int (unix seconds, -1 on parse fail)
 *   datetime.year(ts)/month/day/hour/minute/second/weekday
 *   datetime.add_seconds(ts, n)        -> int
 *   datetime.add_days(ts, n)           -> int
 *   datetime.diff(a, b)                -> int (a - b in seconds)
 *   datetime.iso(ts)                   -> "2026-05-24T12:34:56"
 * ========================================================= */

NATIVE(datetime_now)    { (void)args;(void)argc; return val_int((int64_t)time(NULL)); }

NATIVE(datetime_now_ms) {
    (void)args;(void)argc;
    /* High-resolution millisecond timestamp.
     * Windows: QueryPerformanceCounter gives sub-ms precision.
     * POSIX:   clock_gettime(CLOCK_MONOTONIC) gives ns precision.
     * Fallback: clock() / CLOCKS_PER_SEC (process CPU time).           */
#if defined(_WIN32)
    LARGE_INTEGER freq, cnt;
    if (QueryPerformanceFrequency(&freq) && QueryPerformanceCounter(&cnt))
        return val_int((int64_t)(cnt.QuadPart * 1000LL / freq.QuadPart));
    return val_int((int64_t)GetTickCount64());
#elif defined(CLOCK_MONOTONIC)
    struct timespec ts2;
    clock_gettime(CLOCK_MONOTONIC, &ts2);
    return val_int((int64_t)ts2.tv_sec * 1000LL + (int64_t)ts2.tv_nsec / 1000000LL);
#else
    return val_int((int64_t)time(NULL) * 1000LL
                 + (int64_t)((clock() * 1000LL) / CLOCKS_PER_SEC) % 1000LL);
#endif
}

static int64_t arg_int_or_now(Value** args, int argc, int idx) {
    if (argc <= idx) return (int64_t)time(NULL);
    if (args[idx]->type == VAL_INT)   return args[idx]->as.integer;
    if (args[idx]->type == VAL_FLOAT) return (int64_t)args[idx]->as.number;
    return (int64_t)time(NULL);
}

NATIVE(datetime_format) {
    int64_t ts = arg_int_or_now(args, argc, 0);
    const char* fmt = (argc >= 2 && args[1]->type == VAL_STR)
        ? args[1]->as.string : "%Y-%m-%d %H:%M:%S";
    time_t t = (time_t)ts;
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char buf[128];
    if (strftime(buf, sizeof(buf), fmt, &tmv) == 0) buf[0] = '\0';
    return val_str(buf);
}

NATIVE(datetime_iso) {
    int64_t ts = arg_int_or_now(args, argc, 0);
    time_t t = (time_t)ts;
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char buf[40];
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tmv);
    return val_str(buf);
}

NATIVE(datetime_parse) {
    CHECK_ARGC(datetime.parse, 1);
    if (args[0]->type != VAL_STR) return val_int(-1);
    const char* s = args[0]->as.string;
    /* Accept either:
     *   YYYY-MM-DD
     *   YYYY-MM-DD HH:MM:SS
     *   YYYY-MM-DDTHH:MM:SS
     */
    int Y=0, M=0, D=0, h=0, m=0, ss=0;
    int n = sscanf(s, "%d-%d-%d%*[ T]%d:%d:%d", &Y, &M, &D, &h, &m, &ss);
    if (n < 3) return val_int(-1);
    struct tm tmv = {0};
    tmv.tm_year = Y - 1900;
    tmv.tm_mon  = M - 1;
    tmv.tm_mday = D;
    tmv.tm_hour = h;
    tmv.tm_min  = m;
    tmv.tm_sec  = ss;
    tmv.tm_isdst = -1;
    time_t t = mktime(&tmv);
    if (t == (time_t)-1) return val_int(-1);
    return val_int((int64_t)t);
}

/* Helper: pull a field from broken-down local time */
static Value* dt_field(Value** args, int argc, int which) {
    int64_t ts = arg_int_or_now(args, argc, 0);
    time_t t = (time_t)ts;
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    switch (which) {
        case 0: return val_int((int64_t)(tmv.tm_year + 1900));
        case 1: return val_int((int64_t)(tmv.tm_mon + 1));
        case 2: return val_int((int64_t)tmv.tm_mday);
        case 3: return val_int((int64_t)tmv.tm_hour);
        case 4: return val_int((int64_t)tmv.tm_min);
        case 5: return val_int((int64_t)tmv.tm_sec);
        case 6: return val_int((int64_t)tmv.tm_wday); /* 0=Sun..6=Sat */
    }
    return val_int(0);
}

NATIVE(datetime_year)    { return dt_field(args, argc, 0); }
NATIVE(datetime_month)   { return dt_field(args, argc, 1); }
NATIVE(datetime_day)     { return dt_field(args, argc, 2); }
NATIVE(datetime_hour)    { return dt_field(args, argc, 3); }
NATIVE(datetime_minute)  { return dt_field(args, argc, 4); }
NATIVE(datetime_second)  { return dt_field(args, argc, 5); }
NATIVE(datetime_weekday) { return dt_field(args, argc, 6); }

/* Datetime helpers: read a 64-bit-clean integer from an arg.
 * The module-wide ARG_INT macro casts to `int` first, truncating any value
 * above INT_MAX (2^31 − 1).  Unix timestamps already approach that ceiling
 * and will pass it in 2038; we need full 64-bit precision throughout. */
static int64_t dt_arg64(Value** args, int idx) {
    if (args[idx]->type == VAL_INT)   return args[idx]->as.integer;
    if (args[idx]->type == VAL_FLOAT) return (int64_t)args[idx]->as.number;
    return 0;
}

NATIVE(datetime_add_seconds) {
    CHECK_ARGC(datetime.add_seconds, 2);
    return val_int(dt_arg64(args, 0) + dt_arg64(args, 1));
}

NATIVE(datetime_add_days) {
    CHECK_ARGC(datetime.add_days, 2);
    return val_int(dt_arg64(args, 0) + dt_arg64(args, 1) * 86400LL);
}

NATIVE(datetime_diff) {
    CHECK_ARGC(datetime.diff, 2);
    return val_int(dt_arg64(args, 0) - dt_arg64(args, 1));
}

static void modules_register_datetime_ns(Env* env) {
    env_define(env, "now",         val_native(mod_datetime_now));
    env_define(env, "now_ms",      val_native(mod_datetime_now_ms));
    env_define(env, "format",      val_native(mod_datetime_format));
    env_define(env, "parse",       val_native(mod_datetime_parse));
    env_define(env, "iso",         val_native(mod_datetime_iso));
    env_define(env, "year",        val_native(mod_datetime_year));
    env_define(env, "month",       val_native(mod_datetime_month));
    env_define(env, "day",         val_native(mod_datetime_day));
    env_define(env, "hour",        val_native(mod_datetime_hour));
    env_define(env, "minute",      val_native(mod_datetime_minute));
    env_define(env, "second",      val_native(mod_datetime_second));
    env_define(env, "weekday",     val_native(mod_datetime_weekday));
    env_define(env, "add_seconds", val_native(mod_datetime_add_seconds));
    env_define(env, "add_days",    val_native(mod_datetime_add_days));
    env_define(env, "diff",        val_native(mod_datetime_diff));
}

/* =========================================================
 * path module — cross-platform path manipulation
 * =========================================================
 *   path.join(a, b, ...)     -> str    (combines with platform separator)
 *   path.split(s)            -> [dir, base]
 *   path.dirname(s)          -> str
 *   path.basename(s)         -> str
 *   path.ext(s)              -> str (".sp", "", etc.)
 *   path.stem(s)             -> str (basename without ext)
 *   path.normalize(s)        -> str (forward slashes, no .., trailing /)
 *   path.is_abs(s)           -> bool
 *   path.sep()               -> "/" or "\\"
 * ========================================================= */

#ifdef _WIN32
#define PATHSEP '\\'
#define PATHSEPSTR "\\"
#else
#define PATHSEP '/'
#define PATHSEPSTR "/"
#endif

NATIVE(path_sep) { (void)args;(void)argc; return val_str(PATHSEPSTR); }

NATIVE(path_join) {
    if (argc < 1) return val_str("");
    /* Concatenate all string args with PATHSEP between non-empty parts.
     * If any arg is absolute, reset accumulation from there (POSIX semantics). */
    char buf[4096]; buf[0] = '\0';
    for (int i = 0; i < argc; i++) {
        if (args[i]->type != VAL_STR || !args[i]->as.string) continue;
        const char* p = args[i]->as.string;
        if (!*p) continue;
        /* Absolute? */
        int is_abs = (p[0] == '/' || p[0] == '\\' ||
                      (p[0] && p[1] == ':' && (p[2] == '/' || p[2] == '\\')));
        if (is_abs || buf[0] == '\0') {
            strncpy(buf, p, sizeof(buf)-1);
            buf[sizeof(buf)-1] = '\0';
        } else {
            size_t blen = strlen(buf);
            if (blen && buf[blen-1] != '/' && buf[blen-1] != '\\') {
                if (blen + 1 < sizeof(buf)) { buf[blen++] = PATHSEP; buf[blen] = '\0'; }
            }
            strncat(buf, p, sizeof(buf) - strlen(buf) - 1);
        }
    }
    return val_str(buf);
}

static const char* path_last_sep(const char* s) {
    const char* a = strrchr(s, '/');
    const char* b = strrchr(s, '\\');
    return (a > b) ? a : b;
}

NATIVE(path_dirname) {
    CHECK_ARGC(path.dirname, 1);
    if (args[0]->type != VAL_STR) return val_str("");
    const char* s = args[0]->as.string;
    const char* sep = path_last_sep(s);
    if (!sep) return val_str("");
    size_t len = (size_t)(sep - s);
    /* Preserve root paths: "/foo" → "/", not "" — matches Python semantics
     * and avoids losing the root indicator on absolute paths. */
    if (len == 0) {
        char one[2] = { *sep, '\0' };
        return val_str(one);
    }
    char buf[4096];
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    memcpy(buf, s, len); buf[len] = '\0';
    return val_str(buf);
}

NATIVE(path_basename) {
    CHECK_ARGC(path.basename, 1);
    if (args[0]->type != VAL_STR) return val_str("");
    const char* s = args[0]->as.string;
    const char* sep = path_last_sep(s);
    return val_str(sep ? sep + 1 : s);
}

NATIVE(path_ext) {
    CHECK_ARGC(path.ext, 1);
    if (args[0]->type != VAL_STR) return val_str("");
    const char* s = args[0]->as.string;
    const char* sep = path_last_sep(s);
    const char* base = sep ? sep + 1 : s;
    const char* dot  = strrchr(base, '.');
    if (!dot || dot == base) return val_str("");
    return val_str(dot);
}

NATIVE(path_stem) {
    CHECK_ARGC(path.stem, 1);
    if (args[0]->type != VAL_STR) return val_str("");
    const char* s = args[0]->as.string;
    const char* sep = path_last_sep(s);
    const char* base = sep ? sep + 1 : s;
    const char* dot  = strrchr(base, '.');
    if (!dot || dot == base) return val_str(base);
    size_t len = (size_t)(dot - base);
    char buf[256];
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    memcpy(buf, base, len); buf[len] = '\0';
    return val_str(buf);
}

NATIVE(path_split) {
    CHECK_ARGC(path.split, 1);
    Value* lst = val_list_new();
    if (args[0]->type != VAL_STR) {
        Value* e = val_str(""); val_list_append(lst, e); val_release(e);
        e = val_str(""); val_list_append(lst, e); val_release(e);
        return lst;
    }
    const char* s = args[0]->as.string;
    const char* sep = path_last_sep(s);
    char dirbuf[512] = ""; char basebuf[256] = "";
    if (sep) {
        size_t len = (size_t)(sep - s);
        if (len == 0) {
            /* Preserve root: "/foo" → ("/", "foo") */
            dirbuf[0] = *sep; dirbuf[1] = '\0';
        } else {
            if (len >= sizeof(dirbuf)) len = sizeof(dirbuf) - 1;
            memcpy(dirbuf, s, len); dirbuf[len] = '\0';
        }
        strncpy(basebuf, sep + 1, sizeof(basebuf)-1);
        basebuf[sizeof(basebuf)-1] = '\0';
    } else {
        strncpy(basebuf, s, sizeof(basebuf)-1);
        basebuf[sizeof(basebuf)-1] = '\0';
    }
    Value* d = val_str(dirbuf); val_list_append(lst, d); val_release(d);
    Value* b = val_str(basebuf); val_list_append(lst, b); val_release(b);
    return lst;
}

NATIVE(path_normalize) {
    CHECK_ARGC(path.normalize, 1);
    if (args[0]->type != VAL_STR) return val_str("");
    const char* s = args[0]->as.string;
    char buf[4096];
    size_t pos = 0;
    char prev = '\0';
    for (size_t i = 0; s[i] && pos < sizeof(buf)-1; i++) {
        char c = s[i];
        if (c == '\\') c = '/';
        if (c == '/' && prev == '/') continue; /* collapse // */
        buf[pos++] = c;
        prev = c;
    }
    /* strip trailing slash if not root */
    if (pos > 1 && buf[pos-1] == '/') pos--;
    buf[pos] = '\0';
    return val_str(buf);
}

NATIVE(path_is_abs) {
    CHECK_ARGC(path.is_abs, 1);
    if (args[0]->type != VAL_STR) return val_bool(0);
    const char* s = args[0]->as.string;
    if (!s || !*s) return val_bool(0);
    if (s[0] == '/' || s[0] == '\\') return val_bool(1);
    if (s[0] && s[1] == ':' && (s[2] == '/' || s[2] == '\\')) return val_bool(1);
    return val_bool(0);
}

/* =========================================================
 * path.canonicalize / path.set_jail / path.check_jail
 * =========================================================
 * Pure-string path canonicalization with optional jail.
 * Resolves . and .. without filesystem calls.
 * On Windows, normalises backslash → forward slash first.
 * ========================================================= */

/* Global jail root — empty string = no jail set */
static char g_path_jail[1024] = {0};

/* Normalise and resolve . and .. in a path string.
 * Returns 1 on success (result in out), 0 on jail escape. */
static int path_canon(const char *in, char *out, size_t cap) {
    /* Step 1: normalise separators and copy into working buf */
    char work[2048];
    size_t wi = 0;
    for (size_t i = 0; in[i] && wi + 1 < sizeof(work); i++) {
        char c = in[i];
        if (c == '\\') c = '/';
        work[wi++] = c;
    }
    work[wi] = '\0';

    /* Step 2: collapse duplicate slashes */
    char clean[2048]; size_t ci = 0;
    char prev2 = '\0';
    for (size_t i = 0; work[i] && ci + 1 < sizeof(clean); i++) {
        if (work[i] == '/' && prev2 == '/') continue;
        clean[ci++] = work[i];
        prev2 = work[i];
    }
    clean[ci] = '\0';

    /* Step 3: resolve . and .. using a segment stack */
    /* Each stack entry is a pointer into a copy of clean */
    char buf[4096]; strncpy(buf, clean, sizeof(buf)-1); buf[sizeof(buf)-1]='\0';
    char *segs[256]; int nseg = 0;
    int is_abs = (buf[0] == '/');

    char *p = buf;
    if (is_abs) p++; /* skip leading / */
    char *tok = p;
    for (;;) {
        char c = *p;
        if (c == '/' || c == '\0') {
            *p = '\0';
            if (tok[0] == '\0' || strcmp(tok, ".") == 0) {
                /* skip */
            } else if (strcmp(tok, "..") == 0) {
                if (nseg > 0) nseg--;
            } else {
                if (nseg < 255) segs[nseg++] = tok;
            }
            if (c == '\0') break;
            tok = p + 1;
        }
        p++;
    }

    /* Step 4: reassemble */
    size_t pos = 0;
    if (is_abs) { out[pos++] = '/'; }
    for (int i = 0; i < nseg && pos + 1 < cap; i++) {
        if (i > 0 && pos + 1 < cap) out[pos++] = '/';
        size_t slen = strlen(segs[i]);
        if (pos + slen + 1 >= cap) break;
        memcpy(out + pos, segs[i], slen);
        pos += slen;
    }
    if (pos == 0) out[pos++] = '/'; /* empty → root or "." */
    out[pos] = '\0';

    /* Step 5: jail check */
    if (g_path_jail[0] != '\0') {
        size_t jlen = strlen(g_path_jail);
        if (strncmp(out, g_path_jail, jlen) != 0 ||
            (out[jlen] != '\0' && out[jlen] != '/')) {
            return 0; /* escapes jail */
        }
    }
    return 1;
}

NATIVE(path_canonicalize) {
    CHECK_ARGC(path.canonicalize, 1);
    if (args[0]->type != VAL_STR) return val_str("");
    char out[2048];
    int ok = path_canon(args[0]->as.string ? args[0]->as.string : "", out, sizeof(out));
    if (!ok) {
        interp_error(interp, 0, "path.canonicalize: path escapes jail");
        return NULL;
    }
    return val_str(out);
}

NATIVE(path_set_jail) {
    CHECK_ARGC(path.set_jail, 1);
    if (args[0]->type != VAL_STR) {
        interp_error(interp, 0, "path.set_jail: argument must be a string");
        return NULL;
    }
    /* Canonicalize the jail root itself (without jail check) */
    char tmp_jail[1024] = {0};
    const char *src = args[0]->as.string ? args[0]->as.string : "";
    /* Normalise separators */
    size_t di = 0;
    for (size_t i = 0; src[i] && di + 1 < sizeof(tmp_jail); i++) {
        tmp_jail[di++] = (src[i] == '\\') ? '/' : src[i];
    }
    tmp_jail[di] = '\0';
    strncpy(g_path_jail, tmp_jail, sizeof(g_path_jail)-1);
    g_path_jail[sizeof(g_path_jail)-1] = '\0';
    return val_null();
}

NATIVE(path_check_jail) {
    CHECK_ARGC(path.check_jail, 1);
    if (args[0]->type != VAL_STR) return val_bool(0);
    if (g_path_jail[0] == '\0') return val_bool(1); /* no jail = everything ok */
    char out[2048];
    int ok = path_canon(args[0]->as.string ? args[0]->as.string : "", out, sizeof(out));
    return val_bool(ok);
}

static void modules_register_path_ns(Env* env) {
    env_define(env, "join",        val_native(mod_path_join));
    env_define(env, "split",       val_native(mod_path_split));
    env_define(env, "dirname",     val_native(mod_path_dirname));
    env_define(env, "basename",    val_native(mod_path_basename));
    env_define(env, "ext",         val_native(mod_path_ext));
    env_define(env, "stem",        val_native(mod_path_stem));
    env_define(env, "normalize",   val_native(mod_path_normalize));
    env_define(env, "is_abs",      val_native(mod_path_is_abs));
    env_define(env, "sep",         val_native(mod_path_sep));
    env_define(env, "canonicalize",val_native(mod_path_canonicalize));
    env_define(env, "set_jail",    val_native(mod_path_set_jail));
    env_define(env, "check_jail",  val_native(mod_path_check_jail));
}

/* =========================================================
 * regex module — minimal pattern matcher
 * =========================================================
 *   regex.match(pattern, str)     -> bool   (anywhere in str)
 *   regex.find(pattern, str)      -> int    (start index, -1 if no match)
 *   regex.find_all(pattern, str)  -> [str, str, ...]  (matched substrings)
 *   regex.replace(pat, repl, str) -> str    (replace all matches)
 *   regex.split(pat, str)         -> [str, str, ...]
 *
 * Pattern syntax (subset of regex):
 *   .       — any character
 *   ^ $     — anchors
 *   *       — zero or more of preceding char/class
 *   +       — one or more
 *   ?       — zero or one
 *   \d \w \s — digit / word / whitespace
 *   [abc]   — character class
 *   [^abc]  — negated class
 *   literal characters
 * ========================================================= */

static int rx_class_match(const char* cls, char c) {
    /* cls points at the character after '[' until matching ']'.
     * Returns 1 if c matches the class, 0 otherwise. */
    int negate = 0;
    if (*cls == '^') { negate = 1; cls++; }
    int matched = 0;
    while (*cls && *cls != ']') {
        if (cls[1] == '-' && cls[2] && cls[2] != ']') {
            if (c >= cls[0] && c <= cls[2]) matched = 1;
            cls += 3;
        } else {
            if (*cls == c) matched = 1;
            cls++;
        }
    }
    return negate ? !matched : matched;
}

static int rx_atom_match(const char** pat, char c, int* consumed) {
    /* Try to match one atom (single char, escape, class, or '.') against c.
     * Advances *pat past the atom regardless of match.
     * Sets *consumed=1 on success, 0 otherwise. */
    *consumed = 0;
    if (**pat == '\\') {
        char esc = (*pat)[1];
        if (esc == '\0') return 0;
        *pat += 2;
        if (esc == 'd') { if (c >= '0' && c <= '9') *consumed = 1; return *consumed; }
        if (esc == 'w') { if ((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_') *consumed = 1; return *consumed; }
        if (esc == 's') { if (c==' '||c=='\t'||c=='\n'||c=='\r') *consumed = 1; return *consumed; }
        /* Uppercase negated shorthand classes */
        if (esc == 'D') { if (!(c >= '0' && c <= '9')) *consumed = 1; return *consumed; }
        if (esc == 'W') { if (!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_')) *consumed = 1; return *consumed; }
        if (esc == 'S') { if (!(c==' '||c=='\t'||c=='\n'||c=='\r')) *consumed = 1; return *consumed; }
        if (esc == 'n') { if (c=='\n') *consumed = 1; return *consumed; }
        if (esc == 't') { if (c=='\t') *consumed = 1; return *consumed; }
        if (esc == c)   { *consumed = 1; return 1; }
        return 0;
    }
    if (**pat == '[') {
        const char* cls = *pat + 1;
        const char* end = cls;
        while (*end && *end != ']') end++;
        if (rx_class_match(cls, c)) *consumed = 1;
        *pat = (*end == ']') ? end + 1 : end;
        return *consumed;
    }
    if (**pat == '.') {
        *pat += 1;
        if (c != '\n' && c != '\0') *consumed = 1;
        return *consumed;
    }
    char pc = **pat;
    *pat += 1;
    if (pc == c) { *consumed = 1; return 1; }
    return 0;
}

/* Peek-style: does atom at p match char c?  Does NOT advance p. */
static int rx_atom_peek(const char* p, char c) {
    int consumed = 0;
    const char* tmp = p;
    rx_atom_match(&tmp, c, &consumed);
    return consumed;
}

/* Skip past one atom in pattern (for greedy * + ? handling).
 * Group delimiters '(' and ')' are zero-width — skip a single byte so the
 * outer rx_try sees them as the next "atom" to dispatch on.               */
static const char* rx_atom_skip(const char* p) {
    if (*p == '\\' && p[1]) return p + 2;
    if (*p == '[') {
        const char* e = p + 1;
        while (*e && *e != ']') e++;
        return *e ? e + 1 : e;
    }
    return *p ? p + 1 : p;
}

/* =========================================================
 * Capturing groups
 *
 * Up to 9 groups (\1 ... \9 style numbering, but reported as a 0-indexed
 * list).  Group 0 is implicitly the full match.  A `(` opens the next
 * sequential group; a `)` closes the most recently opened group.  Group
 * boundaries are recorded as offsets into the original input string so
 * the caller can slice them out.
 *
 * Backtracking caveat: on retry the start/end may be re-set; the final
 * values reflect the last attempt that ultimately led to a complete
 * match.  This is sufficient for non-nested, non-alternation patterns
 * which covers the overwhelming majority of real-world use.
 * ========================================================= */

#define RX_MAX_GROUPS 9

typedef struct {
    const char* start;     /* into input string */
    const char* end;       /* into input string (NULL = not yet closed) */
} RxGroup;

typedef struct {
    RxGroup groups[RX_MAX_GROUPS];
    int     next_group;    /* index of the next `(` we'll meet (0..N) */
    int     open_stack[RX_MAX_GROUPS]; /* group indices currently open */
    int     open_depth;
    const char* str_start; /* beginning of the whole input (for \b word boundary) */
} RxCtx;

static void rxctx_init(RxCtx* c) {
    for (int i = 0; i < RX_MAX_GROUPS; i++) {
        c->groups[i].start = NULL;
        c->groups[i].end   = NULL;
    }
    c->next_group = 0;
    c->open_depth = 0;
}

/* Returns the number of input characters consumed if the pattern matches
 * starting at s (anchored at start, may end anywhere).  Returns -1 on no match.
 * Does NOT modify the input string.  `ctx` may be NULL to skip group tracking. */
static int rx_try(const char* pat, const char* s, RxCtx* ctx) {
    if (*pat == '\0') return 0;
    if (*pat == '$' && pat[1] == '\0') return (*s == '\0') ? 0 : -1;

    /* \b — zero-width word boundary: matches between a \w char and a non-\w
     * char (or string edge). \B is the negation. */
    if (pat[0] == '\\' && (pat[1] == 'b' || pat[1] == 'B')) {
        char cur = *s;
        int cur_w = ((cur>='a'&&cur<='z')||(cur>='A'&&cur<='Z')||
                     (cur>='0'&&cur<='9')||cur=='_');
        int prev_w = 0;
        if (ctx && ctx->str_start && s > ctx->str_start) {
            char pv = s[-1];
            prev_w = ((pv>='a'&&pv<='z')||(pv>='A'&&pv<='Z')||
                      (pv>='0'&&pv<='9')||pv=='_');
        }
        int boundary = (prev_w != cur_w);
        if (pat[1] == 'B') boundary = !boundary;
        if (boundary) return rx_try(pat + 2, s, ctx);  /* zero-width: don't advance s */
        return -1;
    }

    /* Alternation (lowest precedence): if a top-level '|' exists, the pattern is
     * a set of alternatives — try each branch, first to match wins. Alternation
     * nested inside a group is reached naturally via the '(' recursion below
     * (the inner segment then has its '|' at depth 0). Escaped \| is skipped so
     * a literal pipe can still be matched. */
    {
        int depth = 0;
        for (const char* q = pat; *q; q++) {
            if (*q == '\\' && q[1]) { q++; continue; }
            if (*q == '(') { depth++; }
            else if (*q == ')') { if (depth > 0) depth--; }
            else if (*q == '|' && depth == 0) {
                size_t llen = (size_t)(q - pat);
                /* Heap-allocate the left branch so long alternatives are not
                 * silently truncated (a fixed buffer would match the wrong,
                 * cut-off subpattern). Small branches use the stack. */
                char stackbuf[256];
                char* left = stackbuf;
                if (llen >= sizeof(stackbuf)) {
                    left = (char*)malloc(llen + 1);
                    if (!left) return -1;  /* OOM: fail the match cleanly */
                }
                memcpy(left, pat, llen);
                left[llen] = '\0';
                int r = rx_try(left, s, ctx);
                if (left != stackbuf) free(left);
                if (r >= 0) return r;
                return rx_try(q + 1, s, ctx);  /* right side (may hold more '|') */
            }
        }
    }

    /* Group open: zero-width — record start, push onto open stack */
    if (*pat == '(') {
        if (ctx && ctx->next_group < RX_MAX_GROUPS) {
            int g = ctx->next_group++;
            ctx->groups[g].start = s;
            ctx->groups[g].end   = NULL;
            ctx->open_stack[ctx->open_depth++] = g;
        }
        return rx_try(pat + 1, s, ctx);
    }
    /* Group close: zero-width — record end of most recently opened */
    if (*pat == ')') {
        if (ctx && ctx->open_depth > 0) {
            int g = ctx->open_stack[--ctx->open_depth];
            ctx->groups[g].end = s;
        }
        return rx_try(pat + 1, s, ctx);
    }

    const char* atom = pat;
    const char* next = rx_atom_skip(atom);
    char quant = *next;

    if (quant == '*' || quant == '+') {
        /* Greedy: consume as many atom matches as possible, then backtrack. */
        int min_count = (quant == '+') ? 1 : 0;
        int max_count = 0;
        const char* p = s;
        while (*p && rx_atom_peek(atom, *p)) { p++; max_count++; }
        for (int k = max_count; k >= min_count; k--) {
            int rest = rx_try(next + 1, s + k, ctx);
            if (rest >= 0) return k + rest;
        }
        return -1;
    }
    if (quant == '?') {
        /* Try one match first, then zero */
        if (*s && rx_atom_peek(atom, *s)) {
            int rest = rx_try(next + 1, s + 1, ctx);
            if (rest >= 0) return 1 + rest;
        }
        return rx_try(next + 1, s, ctx);
    }
    /* Plain atom — must match exactly one char */
    if (!*s || !rx_atom_peek(atom, *s)) return -1;
    int rest = rx_try(next, s + 1, ctx);
    return (rest < 0) ? -1 : 1 + rest;
}

static int rx_search(const char* pat, const char* s,
                     const char** match_start, const char** match_end,
                     RxCtx* ctx) {
    if (ctx) ctx->str_start = s;   /* remember input start for \b */
    if (*pat == '^') {
        if (ctx) { rxctx_init(ctx); ctx->str_start = s; }
        int len = rx_try(pat + 1, s, ctx);
        if (len < 0) return 0;
        if (match_start) *match_start = s;
        if (match_end)   *match_end   = s + len;
        return 1;
    }
    for (const char* p = s; ; p++) {
        if (ctx) rxctx_init(ctx);
        int len = rx_try(pat, p, ctx);
        if (len >= 0) {
            if (match_start) *match_start = p;
            if (match_end)   *match_end   = p + len;
            return 1;
        }
        if (!*p) return 0;
    }
}

NATIVE(regex_match) {
    CHECK_ARGC(regex.match, 2);
    if (args[0]->type != VAL_STR || args[1]->type != VAL_STR) return val_bool(0);
    const char *ms = NULL, *me = NULL;
    RxCtx ctx;
    return val_bool(rx_search(args[0]->as.string, args[1]->as.string, &ms, &me, &ctx));
}

NATIVE(regex_find) {
    CHECK_ARGC(regex.find, 2);
    if (args[0]->type != VAL_STR || args[1]->type != VAL_STR) return val_int(-1);
    const char *ms = NULL, *me = NULL;
    RxCtx ctx;
    if (!rx_search(args[0]->as.string, args[1]->as.string, &ms, &me, &ctx)) return val_int(-1);
    return val_int((int64_t)(ms - args[1]->as.string));
}

/* regex.groups(pat, str) → [full_match, group1, group2, ...] or null
 *
 * Returns a list whose first element is the entire matched substring and
 * whose subsequent elements are the contents of `(...)` capturing groups
 * in left-to-right order.  Returns null when there is no match. Up to 9
 * groups are tracked.                                                     */
NATIVE(regex_groups) {
    CHECK_ARGC(regex.groups, 2);
    if (args[0]->type != VAL_STR || args[1]->type != VAL_STR) return val_null();
    const char *ms = NULL, *me = NULL;
    RxCtx ctx;
    if (!rx_search(args[0]->as.string, args[1]->as.string, &ms, &me, &ctx))
        return val_null();

    Value* lst = val_list_new();
    /* Full match as element 0 */
    size_t flen = (size_t)(me - ms);
    char* fbuf = (char*)malloc(flen + 1);
    if (fbuf) { memcpy(fbuf, ms, flen); fbuf[flen] = '\0';
                Value* sv = val_str_own(fbuf); val_list_append(lst, sv); val_release(sv); }
    /* Each captured group */
    for (int i = 0; i < ctx.next_group; i++) {
        if (!ctx.groups[i].start || !ctx.groups[i].end) {
            Value* nv = val_null(); val_list_append(lst, nv); val_release(nv);
            continue;
        }
        size_t glen = (size_t)(ctx.groups[i].end - ctx.groups[i].start);
        char* gbuf = (char*)malloc(glen + 1);
        if (!gbuf) break;
        memcpy(gbuf, ctx.groups[i].start, glen); gbuf[glen] = '\0';
        Value* gv = val_str_own(gbuf);
        val_list_append(lst, gv);
        val_release(gv);
    }
    return lst;
}

NATIVE(regex_find_all) {
    CHECK_ARGC(regex.find_all, 2);
    Value* lst = val_list_new();
    if (args[0]->type != VAL_STR || args[1]->type != VAL_STR) return lst;
    const char* pat = args[0]->as.string;
    const char* s   = args[1]->as.string;
    const char *ms = NULL, *me = NULL;
    while (*s) {
        if (!rx_search(pat, s, &ms, &me, NULL)) break;
        if (me == ms) {
            /* Zero-width match.  If we're at end-of-string, stop — otherwise
             * advancing me past the null terminator and reading *me on the
             * next iteration is UB. */
            if (!*me) break;
            me++;
        }
        size_t len = (size_t)(me - ms);
        char* buf = (char*)malloc(len + 1);
        if (!buf) break;
        memcpy(buf, ms, len); buf[len] = '\0';
        Value* sv = val_str_own(buf);
        val_list_append(lst, sv);
        val_release(sv);
        s = me;
    }
    return lst;
}

NATIVE(regex_replace) {
    CHECK_ARGC(regex.replace, 3);
    if (args[0]->type != VAL_STR || args[1]->type != VAL_STR ||
        args[2]->type != VAL_STR) return val_str("");
    const char* pat  = args[0]->as.string;
    const char* repl = args[1]->as.string;
    const char* s    = args[2]->as.string;
    size_t cap = 256, pos = 0;
    char* out = (char*)malloc(cap);
    if (!out) return val_str("");
    const char *ms = NULL, *me = NULL;
    while (*s) {
        if (!rx_search(pat, s, &ms, &me, NULL)) break;
        /* copy [s..ms) */
        size_t pre = (size_t)(ms - s);
        if (pos + pre + 1 >= cap) { cap = (pos + pre + 256) * 2; char* nb = (char*)realloc(out, cap); if (!nb) { free(out); return val_str(""); } out = nb; }
        memcpy(out + pos, s, pre); pos += pre;
        /* copy replacement */
        size_t rl = strlen(repl);
        if (pos + rl + 1 >= cap) { cap = (pos + rl + 256) * 2; char* nb = (char*)realloc(out, cap); if (!nb) { free(out); return val_str(""); } out = nb; }
        memcpy(out + pos, repl, rl); pos += rl;
        if (me == ms) { if (*me) { out[pos++] = *me; me++; } else break; }
        s = me;
    }
    /* copy trailing */
    size_t tail = strlen(s);
    if (pos + tail + 1 >= cap) { cap = pos + tail + 1; char* nb = (char*)realloc(out, cap); if (!nb) { free(out); return val_str(""); } out = nb; }
    memcpy(out + pos, s, tail); pos += tail;
    out[pos] = '\0';
    return val_str_own(out);
}

NATIVE(regex_split) {
    CHECK_ARGC(regex.split, 2);
    Value* lst = val_list_new();
    if (args[0]->type != VAL_STR || args[1]->type != VAL_STR) return lst;
    const char* pat = args[0]->as.string;
    const char* s   = args[1]->as.string;
    const char *ms = NULL, *me = NULL;
    while (*s) {
        if (!rx_search(pat, s, &ms, &me, NULL)) break;
        /* A zero-width match exactly at end-of-string is degenerate: there is
         * nothing left to split.  Skip the match and let the tail logic below
         * push the remaining content once.  Otherwise we'd push both the
         * pre-match (= entire remainder) AND the tail, duplicating it. */
        if (me == ms && !*me) break;
        size_t pre = (size_t)(ms - s);
        char* buf = (char*)malloc(pre + 1);
        if (!buf) break;
        memcpy(buf, s, pre); buf[pre] = '\0';
        Value* sv = val_str_own(buf);
        val_list_append(lst, sv);
        val_release(sv);
        if (me == ms) {
            /* Zero-width match somewhere mid-string — advance by one to
             * avoid infinite loop.  Safe to dereference *me here because
             * the !*me case was already handled above. */
            me++;
        }
        s = me;
    }
    Value* tail = val_str(s);
    val_list_append(lst, tail);
    val_release(tail);
    return lst;
}

static void modules_register_regex_ns(Env* env) {
    env_define(env, "match",    val_native(mod_regex_match));
    env_define(env, "find",     val_native(mod_regex_find));
    env_define(env, "find_all", val_native(mod_regex_find_all));
    env_define(env, "groups",   val_native(mod_regex_groups));
    env_define(env, "replace",  val_native(mod_regex_replace));
    env_define(env, "split",    val_native(mod_regex_split));
}

/* =========================================================
 * result module — error-as-value helpers
 * =========================================================
 *   ok(value)        -> dict {"__ok__": true,  "value": value}
 *   err(message)     -> dict {"__ok__": false, "error": msg}
 *   is_ok(r)         -> bool
 *   is_err(r)        -> bool
 *   unwrap(r)        -> value (raises error if r is err)
 *   unwrap_or(r, d)  -> value (returns d if r is err)
 *   try_chain(r, fn) -> applies fn(value) only if ok; passes err through
 * ========================================================= */

NATIVE(result_ok) {
    CHECK_ARGC(ok, 1);
    Value* d = val_map_new();
    Value* flag = val_bool(1);
    val_map_set(d, "__ok__", flag);
    val_release(flag);
    val_map_set(d, "value", args[0]);
    return d;
}

NATIVE(result_err) {
    CHECK_ARGC(err, 1);
    Value* d = val_map_new();
    Value* flag = val_bool(0);
    val_map_set(d, "__ok__", flag);
    val_release(flag);
    val_map_set(d, "error", args[0]);
    return d;
}

static int result_is_ok(Value* v) {
    if (!v || v->type != VAL_MAP) return 0;
    /* val_map_get returns BORROWED ref — do not release. */
    Value* flag = val_map_get(v, "__ok__");
    return (flag && flag->type == VAL_BOOL && flag->as.boolean);
}

NATIVE(result_is_ok) {
    CHECK_ARGC(is_ok, 1);
    return val_bool(result_is_ok(args[0]));
}

NATIVE(result_is_err) {
    CHECK_ARGC(is_err, 1);
    if (!args[0] || args[0]->type != VAL_MAP) return val_bool(0);
    Value* flag = val_map_get(args[0], "__ok__");
    if (!flag) return val_bool(0);
    return val_bool(flag->type == VAL_BOOL && !flag->as.boolean);
}

NATIVE(result_unwrap) {
    CHECK_ARGC(unwrap, 1);
    if (!result_is_ok(args[0])) {
        Value* e = (args[0] && args[0]->type == VAL_MAP)
                   ? val_map_get(args[0], "error") : NULL;
        if (e && e->type == VAL_STR) {
            interp_error(interp, 0, "unwrap(): %s", e->as.string);
        } else {
            interp_error(interp, 0, "unwrap() on error result");
        }
        return val_null();
    }
    Value* v = val_map_get(args[0], "value");
    return v ? val_retain(v) : val_null();
}

NATIVE(result_unwrap_or) {
    CHECK_ARGC(unwrap_or, 2);
    if (result_is_ok(args[0])) {
        Value* v = val_map_get(args[0], "value");
        return v ? val_retain(v) : val_retain(args[1]);
    }
    return val_retain(args[1]);
}

static void modules_register_result_ns(Env* env) {
    env_define(env, "ok",         val_native(mod_result_ok));
    env_define(env, "err",        val_native(mod_result_err));
    env_define(env, "is_ok",      val_native(mod_result_is_ok));
    env_define(env, "is_err",     val_native(mod_result_is_err));
    env_define(env, "unwrap",     val_native(mod_result_unwrap));
    env_define(env, "unwrap_or", val_native(mod_result_unwrap_or));
}

/* Register result helpers as TOP-LEVEL builtins too (no import needed) */
static void modules_register_result_global(Env* env) {
    env_define(env, "ok",        val_native(mod_result_ok));
    env_define(env, "err",       val_native(mod_result_err));
    env_define(env, "is_ok",     val_native(mod_result_is_ok));
    env_define(env, "is_err",    val_native(mod_result_is_err));
    env_define(env, "unwrap",    val_native(mod_result_unwrap));
    env_define(env, "unwrap_or", val_native(mod_result_unwrap_or));
}

/* =========================================================
 * keyring module — OS credential store integration
 *
 * Windows: Windows Credential Manager (CredWrite / CredRead / CredDelete)
 * macOS  : not implemented (stub returns false / null)
 * Linux  : not implemented (stub returns false / null)
 *
 * SPECTRA API:
 *   keyring.set(service, account, secret) → bool
 *   keyring.get(service, account)         → string | null
 *   keyring.delete(service, account)      → bool
 *
 * TargetName convention: "spectra/<service>/<account>"
 * ========================================================= */

#ifdef _WIN32
#include <wincred.h>
/* Build with -lcredui (added to build.bat) */

/* Build wide-char TargetName: L"spectra/<service>/<account>" */
static LPWSTR keyring_target(const char* service, const char* account) {
    /* Prefix + two separators + NUL */
    size_t need = 8 + strlen(service) + 1 + strlen(account) + 1; /* "spectra/" svc "/" acc NUL */
    char* narrow = (char*)malloc(need);
    if (!narrow) return NULL;
    snprintf(narrow, need, "spectra/%s/%s", service, account);
    /* Convert to UTF-16 */
    int wlen = MultiByteToWideChar(CP_UTF8, 0, narrow, -1, NULL, 0);
    free(narrow);
    if (wlen <= 0) return NULL;
    LPWSTR wide = (LPWSTR)malloc((size_t)wlen * sizeof(WCHAR));
    if (!wide) return NULL;
    MultiByteToWideChar(CP_UTF8, 0,
        /* rebuild narrow inline */ (snprintf((char*)wide, (size_t)wlen * sizeof(WCHAR),
                                    "spectra/%s/%s", service, account), (char*)wide),
        -1, wide, wlen);
    return wide;
}

/* Cleaner helper that avoids the inline cast trick above */
static LPWSTR keyring_target_clean(const char* service, const char* account) {
    size_t need = 8 + strlen(service) + 2 + strlen(account) + 1;
    char* narrow = (char*)malloc(need);
    if (!narrow) return NULL;
    snprintf(narrow, need, "spectra/%s/%s", service, account);
    int wlen = MultiByteToWideChar(CP_UTF8, 0, narrow, -1, NULL, 0);
    if (wlen <= 0) { free(narrow); return NULL; }
    LPWSTR wide = (LPWSTR)malloc((size_t)wlen * sizeof(WCHAR));
    if (!wide) { free(narrow); return NULL; }
    MultiByteToWideChar(CP_UTF8, 0, narrow, -1, wide, wlen);
    free(narrow);
    return wide;
}
#endif /* _WIN32 */

/* keyring.set(service, account, secret) → bool */
NATIVE(keyring_set) {
    CHECK_ARGC(keyring.set, 3);
    if (args[0]->type != VAL_STR || args[1]->type != VAL_STR || args[2]->type != VAL_STR) {
        interp_error(interp, 0, "keyring.set: all three args must be strings");
        return NULL;
    }
    const char* service = args[0]->as.string;
    const char* account = args[1]->as.string;
    const char* secret  = args[2]->as.string;
    if (!service || !account || !secret) return val_bool(0);

#ifdef _WIN32
    LPWSTR target = keyring_target_clean(service, account);
    if (!target) return val_bool(0);

    CREDENTIALW cred;
    memset(&cred, 0, sizeof(cred));
    cred.Type                 = CRED_TYPE_GENERIC;
    cred.TargetName           = target;
    cred.CredentialBlobSize   = (DWORD)strlen(secret);
    cred.CredentialBlob       = (LPBYTE)secret;
    cred.Persist              = CRED_PERSIST_LOCAL_MACHINE;

    BOOL ok = CredWriteW(&cred, 0);
    free(target);
    return val_bool(ok ? 1 : 0);
#else
    (void)service; (void)account; (void)secret;
    fprintf(stderr, "[keyring] keyring.set: not implemented on this platform\n");
    return val_bool(0);
#endif
}

/* keyring.get(service, account) → string | null */
NATIVE(keyring_get) {
    CHECK_ARGC(keyring.get, 2);
    if (args[0]->type != VAL_STR || args[1]->type != VAL_STR) {
        interp_error(interp, 0, "keyring.get: both args must be strings");
        return NULL;
    }
    const char* service = args[0]->as.string;
    const char* account = args[1]->as.string;
    if (!service || !account) return val_null();

#ifdef _WIN32
    LPWSTR target = keyring_target_clean(service, account);
    if (!target) return val_null();

    PCREDENTIALW pcred = NULL;
    BOOL ok = CredReadW(target, CRED_TYPE_GENERIC, 0, &pcred);
    free(target);
    if (!ok || !pcred) return val_null();

    /* CredentialBlob is raw bytes — copy to NUL-terminated string */
    DWORD blob_size = pcred->CredentialBlobSize;
    char* result = (char*)malloc(blob_size + 1);
    if (!result) { CredFree(pcred); return val_null(); }
    memcpy(result, pcred->CredentialBlob, blob_size);
    result[blob_size] = '\0';
    CredFree(pcred);
    return val_str_own(result);
#else
    (void)service; (void)account;
    return val_null();
#endif
}

/* keyring.delete(service, account) → bool */
NATIVE(keyring_delete) {
    CHECK_ARGC(keyring.delete, 2);
    if (args[0]->type != VAL_STR || args[1]->type != VAL_STR) {
        interp_error(interp, 0, "keyring.delete: both args must be strings");
        return NULL;
    }
    const char* service = args[0]->as.string;
    const char* account = args[1]->as.string;
    if (!service || !account) return val_bool(0);

#ifdef _WIN32
    LPWSTR target = keyring_target_clean(service, account);
    if (!target) return val_bool(0);
    BOOL ok = CredDeleteW(target, CRED_TYPE_GENERIC, 0);
    free(target);
    return val_bool(ok ? 1 : 0);
#else
    (void)service; (void)account;
    return val_bool(0);
#endif
}

static void modules_register_keyring_ns(Env* env) {
    env_define(env, "set",    val_native(mod_keyring_set));
    env_define(env, "get",    val_native(mod_keyring_get));
    env_define(env, "delete", val_native(mod_keyring_delete));
#ifdef _WIN32
    env_define(env, "platform", val_str("windows"));
#elif defined(__APPLE__)
    env_define(env, "platform", val_str("macos-not-implemented"));
#else
    env_define(env, "platform", val_str("linux-not-implemented"));
#endif
}

/* =========================================================
 * quantum module — classical simulations of quantum algorithms
 *
 * shor(n)                     → [p, q] such that p*q == n
 * grover_search(list, target) → first index of target, or -1
 * qft(list)                   → DFT magnitudes (real-only input)
 * ========================================================= */

/* Greatest common divisor (Euclidean) */
static int64_t qm_gcd(int64_t a, int64_t b) {
    while (b) { int64_t t = b; b = a % b; a = t; }
    return a < 0 ? -a : a;
}

/* Modular exponentiation: (base^exp) % mod */
static int64_t qm_modpow(int64_t base, int64_t exp, int64_t mod) {
    int64_t result = 1;
    base %= mod;
    while (exp > 0) {
        if (exp & 1) result = result * base % mod;
        exp >>= 1;
        base = base * base % mod;
    }
    return result;
}

/* shor(n) — classical simulation, returns [p, q] */
NATIVE(quantum_shor) {
    CHECK_ARGC(quantum.shor, 1);
    int64_t n = (args[0]->type == VAL_INT) ? args[0]->as.integer
                                           : (int64_t)args[0]->as.number;
    if (n <= 1) {
        Value* lst = val_list_new();
        val_list_append_own(lst, val_int(1));
        val_list_append_own(lst, val_int(n > 0 ? n : 1));
        return lst;
    }
    /* Trivial: even number */
    if (n % 2 == 0) {
        Value* lst = val_list_new();
        val_list_append_own(lst, val_int(2));
        val_list_append_own(lst, val_int(n / 2));
        return lst;
    }
    /* Period-finding via modular exponentiation */
    /* Try small bases a = 2..min(n-1, 20) */
    for (int64_t a = 2; a < n && a <= 20; a++) {
        int64_t g = qm_gcd(a, n);
        if (g > 1) {
            Value* lst = val_list_new();
            val_list_append_own(lst, val_int(g));
            val_list_append_own(lst, val_int(n / g));
            return lst;
        }
        /* Find period r: smallest r such that a^r ≡ 1 (mod n) */
        int64_t r = 1;
        int64_t cur = a % n;
        while (cur != 1 && r < n) { cur = cur * a % n; r++; }
        if (r % 2 != 0) continue;
        int64_t x = qm_modpow(a, r / 2, n);
        int64_t p = qm_gcd(x - 1, n);
        int64_t q = qm_gcd(x + 1, n);
        if (p > 1 && p < n) {
            Value* lst = val_list_new();
            val_list_append_own(lst, val_int(p));
            val_list_append_own(lst, val_int(n / p));
            return lst;
        }
        if (q > 1 && q < n) {
            Value* lst = val_list_new();
            val_list_append_own(lst, val_int(q));
            val_list_append_own(lst, val_int(n / q));
            return lst;
        }
    }
    /* Fallback: n is prime (or we couldn't factor it) */
    Value* lst = val_list_new();
    val_list_append_own(lst, val_int(1));
    val_list_append_own(lst, val_int(n));
    return lst;
}

/* grover_search(list, target) — linear search (classical simulation) */
NATIVE(quantum_grover_search) {
    CHECK_ARGC(quantum.grover_search, 2);
    if (args[0]->type != VAL_LIST) {
        interp_error(interp, 0, "grover_search: first arg must be a list");
        return NULL;
    }
    Value* lst    = args[0];
    Value* target = args[1];
    int    n      = lst->as.list->length;
    for (int i = 0; i < n; i++) {
        Value* item = val_list_get(lst, i);
        if (item && val_equal(item, target)) return val_int((int64_t)i);
    }
    return val_int(-1);
}

/* qft(list) — classical DFT, returns list of N magnitudes */
NATIVE(quantum_qft) {
    CHECK_ARGC(quantum.qft, 1);
    if (args[0]->type != VAL_LIST) {
        interp_error(interp, 0, "qft: arg must be a list");
        return NULL;
    }
    Value* in_lst = args[0];
    int    N      = in_lst->as.list->length;
    if (N == 0) return val_list_new();

    /* Read input as real doubles */
    double* x = (double*)calloc((size_t)N, sizeof(double));
    if (!x) { interp_error(interp, 0, "qft: out of memory"); return NULL; }
    for (int i = 0; i < N; i++) {
        Value* v = val_list_get(in_lst, i);
        x[i] = v ? ((v->type == VAL_INT)   ? (double)v->as.integer
                  : (v->type == VAL_FLOAT) ? v->as.number : 0.0)
                 : 0.0;
    }

    /* DFT: X[k] = sum_{n=0}^{N-1} x[n] * (cos(2pi*n*k/N) - i*sin(2pi*n*k/N))
     * Return magnitudes |X[k]| */
    Value* out = val_list_new();
    for (int k = 0; k < N; k++) {
        double re = 0.0, im = 0.0;
        for (int ni = 0; ni < N; ni++) {
            double angle = 2.0 * 3.14159265358979323846 * ni * k / N;
            re += x[ni] * cos(angle);
            im -= x[ni] * sin(angle);
        }
        val_list_append_own(out, val_float(sqrt(re * re + im * im)));
    }
    free(x);
    return out;
}

static void modules_register_quantum_ns(Env* env) {
    env_define(env, "shor",          val_native(mod_quantum_shor));
    env_define(env, "grover_search", val_native(mod_quantum_grover_search));
    env_define(env, "qft",           val_native(mod_quantum_qft));
}

/* =========================================================
 * trust module — Ed25519 key generation, signing, and verification
 *
 * trust.keygen()                      → [pk_hex, sk_hex]
 * trust.sign(message, sk_hex)         → sig_hex string
 * trust.verify(message, sig_hex, pk_hex) → bool
 *
 * Multi-signature (M-of-N cosigning):
 * trust.cosign_create(message, sk_hex) → envelope map
 * trust.cosign_add(envelope, sk_hex)   → updated envelope map
 * trust.cosign_verify(envelope, pk_list, m) → bool
 *
 * Hex encoding helpers (shared with spsig.c via hex_encode) */

/* Hex decode helper: hex string → bytes.  Returns byte count or 0 on error. */
static size_t trust_hex_decode(const char* in, uint8_t* out, size_t cap) {
    size_t n = 0, len = in ? strlen(in) : 0;
    if (len & 1) return 0;
    for (size_t i = 0; i < len && n < cap; i += 2) {
        char a = in[i], b = in[i+1];
        int va = (a>='0'&&a<='9') ? a-'0' : (a>='a'&&a<='f') ? a-'a'+10 : (a>='A'&&a<='F') ? a-'A'+10 : -1;
        int vb = (b>='0'&&b<='9') ? b-'0' : (b>='a'&&b<='f') ? b-'a'+10 : (b>='A'&&b<='F') ? b-'A'+10 : -1;
        if (va < 0 || vb < 0) return 0;
        out[n++] = (uint8_t)((va << 4) | vb);
    }
    return n;
}

/* Hex encode: bytes → hex string (lowercase).  out must have 2*n+1 bytes. */
static void trust_hex_encode(const uint8_t* in, size_t n, char* out) {
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[i*2]   = hx[in[i] >> 4];
        out[i*2+1] = hx[in[i] & 0xf];
    }
    out[n*2] = '\0';
}

/* trust.keygen() → [pk_hex, sk_hex] */
NATIVE(trust_keygen) {
    (void)args; (void)argc;
    uint8_t pk[32], sk[64];
    if (!ed25519_keygen(pk, sk)) {
        interp_error(interp, 0, "trust.keygen: RNG failure");
        return NULL;
    }
    char pk_hex[65], sk_hex[129];
    trust_hex_encode(pk, 32, pk_hex);
    trust_hex_encode(sk, 64, sk_hex);
    Value* lst = val_list_new();
    val_list_append_own(lst, val_str(pk_hex));
    val_list_append_own(lst, val_str(sk_hex));
    return lst;
}

/* trust.sign(message, sk_hex) → sig_hex */
NATIVE(trust_sign) {
    CHECK_ARGC(trust.sign, 2);
    if (args[0]->type != VAL_STR || args[1]->type != VAL_STR) {
        interp_error(interp, 0, "trust.sign: message and sk_hex must be strings");
        return NULL;
    }
    const char* msg    = args[0]->as.string ? args[0]->as.string : "";
    const char* sk_hex = args[1]->as.string ? args[1]->as.string : "";
    uint8_t sk[64];
    if (trust_hex_decode(sk_hex, sk, 64) != 64) {
        interp_error(interp, 0, "trust.sign: sk_hex must be 128 hex chars (64 bytes)");
        return NULL;
    }
    uint8_t sig[64];
    ed25519_sign(sig, (const uint8_t*)msg, strlen(msg), sk);
    char sig_hex[129];
    trust_hex_encode(sig, 64, sig_hex);
    return val_str(sig_hex);
}

/* trust.verify(message, sig_hex, pk_hex) → bool */
NATIVE(trust_verify) {
    CHECK_ARGC(trust.verify, 3);
    if (args[0]->type != VAL_STR || args[1]->type != VAL_STR || args[2]->type != VAL_STR) {
        interp_error(interp, 0, "trust.verify: all args must be strings");
        return NULL;
    }
    const char* msg     = args[0]->as.string ? args[0]->as.string : "";
    const char* sig_hex = args[1]->as.string ? args[1]->as.string : "";
    const char* pk_hex  = args[2]->as.string ? args[2]->as.string : "";
    uint8_t sig[64], pk[32];
    if (trust_hex_decode(sig_hex, sig, 64) != 64) return val_bool(0);
    if (trust_hex_decode(pk_hex,  pk,  32) != 32) return val_bool(0);
    int ok = ed25519_verify(sig, (const uint8_t*)msg, strlen(msg), pk);
    return val_bool(ok);
}

/* ── Cosigning (M-of-N threshold) ──────────────────────────────────── *
 * Envelope is a VAL_MAP:
 *   { msg: "...", sigs: [sig1_hex, ...], signers: [pk1_hex, ...] }
 * ─────────────────────────────────────────────────────────────────── */

/* trust.cosign_create(message, sk_hex) → envelope */
NATIVE(trust_cosign_create) {
    CHECK_ARGC(trust.cosign_create, 2);
    if (args[0]->type != VAL_STR || args[1]->type != VAL_STR) {
        interp_error(interp, 0, "trust.cosign_create: message and sk_hex must be strings");
        return NULL;
    }
    const char* msg    = args[0]->as.string ? args[0]->as.string : "";
    const char* sk_hex = args[1]->as.string ? args[1]->as.string : "";
    uint8_t sk[64];
    if (trust_hex_decode(sk_hex, sk, 64) != 64) {
        interp_error(interp, 0, "trust.cosign_create: invalid sk_hex");
        return NULL;
    }
    /* Sign */
    uint8_t sig[64];
    ed25519_sign(sig, (const uint8_t*)msg, strlen(msg), sk);
    char sig_hex[129];
    trust_hex_encode(sig, 64, sig_hex);
    /* Extract pk from sk (sk = seed || pk) */
    char pk_hex[65];
    trust_hex_encode(sk + 32, 32, pk_hex);
    /* Build envelope */
    Value* env_map = val_map_new();
    val_map_set_own(env_map, "msg", val_str(msg));
    Value* sigs = val_list_new();
    val_list_append_own(sigs, val_str(sig_hex));
    val_map_set(env_map, "sigs", sigs);
    val_release(sigs);
    Value* signers = val_list_new();
    val_list_append_own(signers, val_str(pk_hex));
    val_map_set(env_map, "signers", signers);
    val_release(signers);
    return env_map;
}

/* trust.cosign_add(envelope, sk_hex) → updated envelope */
NATIVE(trust_cosign_add) {
    CHECK_ARGC(trust.cosign_add, 2);
    if (args[0]->type != VAL_MAP) {
        interp_error(interp, 0, "trust.cosign_add: first arg must be a map (envelope)");
        return NULL;
    }
    if (args[1]->type != VAL_STR) {
        interp_error(interp, 0, "trust.cosign_add: sk_hex must be a string");
        return NULL;
    }
    Value* envelope = args[0];
    const char* sk_hex = args[1]->as.string ? args[1]->as.string : "";
    uint8_t sk[64];
    if (trust_hex_decode(sk_hex, sk, 64) != 64) {
        interp_error(interp, 0, "trust.cosign_add: invalid sk_hex");
        return NULL;
    }
    Value* msg_val = val_map_get(envelope, "msg");
    const char* msg = (msg_val && msg_val->type == VAL_STR && msg_val->as.string)
                      ? msg_val->as.string : "";
    /* Sign */
    uint8_t sig[64];
    ed25519_sign(sig, (const uint8_t*)msg, strlen(msg), sk);
    char sig_hex[129];
    trust_hex_encode(sig, 64, sig_hex);
    /* Extract pk from sk */
    char pk_hex[65];
    trust_hex_encode(sk + 32, 32, pk_hex);
    /* Clone envelope and append */
    Value* new_env = val_map_new();
    val_map_set_own(new_env, "msg", val_str(msg));
    /* Clone sigs list */
    Value* old_sigs = val_map_get(envelope, "sigs");
    Value* new_sigs = val_list_new();
    if (old_sigs && old_sigs->type == VAL_LIST) {
        for (int i = 0; i < old_sigs->as.list->length; i++)
            val_list_append(new_sigs, old_sigs->as.list->items[i]);
    }
    val_list_append_own(new_sigs, val_str(sig_hex));
    val_map_set(new_env, "sigs", new_sigs);
    val_release(new_sigs);
    /* Clone signers list */
    Value* old_signers = val_map_get(envelope, "signers");
    Value* new_signers = val_list_new();
    if (old_signers && old_signers->type == VAL_LIST) {
        for (int i = 0; i < old_signers->as.list->length; i++)
            val_list_append(new_signers, old_signers->as.list->items[i]);
    }
    val_list_append_own(new_signers, val_str(pk_hex));
    val_map_set(new_env, "signers", new_signers);
    val_release(new_signers);
    return new_env;
}

/* trust.cosign_verify(envelope, pk_list, m) → bool
 * Returns true if at least m of the public keys in pk_list have valid
 * signatures in the envelope.                                          */
NATIVE(trust_cosign_verify) {
    CHECK_ARGC(trust.cosign_verify, 3);
    if (args[0]->type != VAL_MAP) {
        interp_error(interp, 0, "trust.cosign_verify: first arg must be a map (envelope)");
        return NULL;
    }
    if (args[1]->type != VAL_LIST) {
        interp_error(interp, 0, "trust.cosign_verify: second arg must be a list of pk_hex strings");
        return NULL;
    }
    int m = (args[2]->type == VAL_INT) ? (int)args[2]->as.integer :
            (args[2]->type == VAL_FLOAT) ? (int)args[2]->as.number : 1;

    Value* envelope = args[0];
    SpectList* pk_list = args[1]->as.list;

    Value* msg_val  = val_map_get(envelope, "msg");
    Value* sigs_val = val_map_get(envelope, "sigs");
    Value* sign_val = val_map_get(envelope, "signers");
    if (!msg_val || msg_val->type != VAL_STR) return val_bool(0);
    if (!sigs_val || sigs_val->type != VAL_LIST) return val_bool(0);
    if (!sign_val || sign_val->type != VAL_LIST) return val_bool(0);

    const char* msg = msg_val->as.string ? msg_val->as.string : "";
    SpectList* sigs    = sigs_val->as.list;
    SpectList* signers = sign_val->as.list;
    int nsigs = sigs->length < signers->length ? sigs->length : signers->length;

    int count = 0;
    /* For each public key in pk_list, check if it appears in signers with valid sig */
    for (int pi = 0; pi < pk_list->length; pi++) {
        Value* pv = pk_list->items[pi];
        if (!pv || pv->type != VAL_STR || !pv->as.string) continue;
        uint8_t pk[32];
        if (trust_hex_decode(pv->as.string, pk, 32) != 32) continue;
        /* Find this pk in signers */
        for (int si = 0; si < nsigs; si++) {
            Value* sv = signers->items[si];
            if (!sv || sv->type != VAL_STR || !sv->as.string) continue;
            uint8_t spk[32];
            if (trust_hex_decode(sv->as.string, spk, 32) != 32) continue;
            /* Constant-time compare pks */
            unsigned diff = 0;
            for (int bi = 0; bi < 32; bi++) diff |= pk[bi] ^ spk[bi];
            if (diff != 0) continue;
            /* pk matches — verify the signature */
            Value* sig_val2 = sigs->items[si];
            if (!sig_val2 || sig_val2->type != VAL_STR || !sig_val2->as.string) continue;
            uint8_t sig[64];
            if (trust_hex_decode(sig_val2->as.string, sig, 64) != 64) continue;
            if (ed25519_verify(sig, (const uint8_t*)msg, strlen(msg), pk)) {
                count++;
                break; /* each pk counts at most once */
            }
        }
    }
    return val_bool(count >= m);
}

static void modules_register_trust_ns(Env* env) {
    env_define(env, "keygen",         val_native(mod_trust_keygen));
    env_define(env, "sign",           val_native(mod_trust_sign));
    env_define(env, "verify",         val_native(mod_trust_verify));
    env_define(env, "cosign_create",  val_native(mod_trust_cosign_create));
    env_define(env, "cosign_add",     val_native(mod_trust_cosign_add));
    env_define(env, "cosign_verify",  val_native(mod_trust_cosign_verify));
}

/* =========================================================
 * sqlite module
 *
 * sqlite.open(path)            → map {__type__="sqlite_db", __handle__=int}
 * sqlite.exec(db, sql)         → bool
 * sqlite.query(db, sql)        → list of maps (column name → value)
 * sqlite.query(db, sql, params)→ list of maps (with bound parameters)
 * sqlite.close(db)             → null
 * ========================================================= */

#ifdef _WIN32
/* SQLite uses POSIX APIs that MinGW provides; no special guards needed */
#define SQLITE_API __declspec(dllexport)
#endif
#include "../runtime/sqlite3.h"
#include <stdint.h>

/* Helper: extract sqlite3* handle from a SPECTRA db map */
static sqlite3* sqlite_get_handle(Value* db_map) {
    if (!db_map || db_map->type != VAL_MAP) return NULL;
    Value* hv = val_map_get(db_map, "__handle__");
    if (!hv || hv->type != VAL_INT) return NULL;
    return (sqlite3*)(intptr_t)hv->as.integer;
}

/* sqlite.open(path) → map */
NATIVE(sqlite_open) {
    CHECK_ARGC(sqlite.open, 1);
    if (args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "sqlite.open: path must be a string");
        return NULL;
    }
    sqlite3* db = NULL;
    int rc = sqlite3_open(args[0]->as.string, &db);
    if (rc != SQLITE_OK) {
        interp_error(interp, 0, "sqlite.open: %s", sqlite3_errmsg(db));
        sqlite3_close(db);
        return NULL;
    }
    Value* map = val_map_new();
    val_map_set_own(map, "__type__",   val_str("sqlite_db"));
    val_map_set_own(map, "__handle__", val_int((int64_t)(intptr_t)db));
    return map;
}

/* sqlite.exec(db, sql) → bool */
NATIVE(sqlite_exec) {
    CHECK_ARGC(sqlite.exec, 2);
    sqlite3* db = sqlite_get_handle(args[0]);
    if (!db) { interp_error(interp, 0, "sqlite.exec: first arg must be a sqlite db"); return NULL; }
    if (args[1]->type != VAL_STR || !args[1]->as.string) {
        interp_error(interp, 0, "sqlite.exec: sql must be a string");
        return NULL;
    }
    char* errmsg = NULL;
    int rc = sqlite3_exec(db, args[1]->as.string, NULL, NULL, &errmsg);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "[sqlite] exec error: %s\n", errmsg ? errmsg : "unknown");
        sqlite3_free(errmsg);
        return val_bool(0);
    }
    return val_bool(1);
}

/* sqlite.query(db, sql) or sqlite.query(db, sql, params_list) → list of maps */
NATIVE(sqlite_query) {
    CHECK_ARGC(sqlite.query, 2);
    sqlite3* db = sqlite_get_handle(args[0]);
    if (!db) { interp_error(interp, 0, "sqlite.query: first arg must be a sqlite db"); return NULL; }
    if (args[1]->type != VAL_STR || !args[1]->as.string) {
        interp_error(interp, 0, "sqlite.query: sql must be a string");
        return NULL;
    }

    sqlite3_stmt* stmt = NULL;
    int rc = sqlite3_prepare_v2(db, args[1]->as.string, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        interp_error(interp, 0, "sqlite.query: prepare error: %s", sqlite3_errmsg(db));
        return NULL;
    }

    /* Bind parameters if provided */
    if (argc >= 3 && args[2] && args[2]->type == VAL_LIST) {
        SpectList* params = args[2]->as.list;
        for (int i = 0; i < params->length; i++) {
            Value* p = params->items[i];
            if (!p) {
                sqlite3_bind_null(stmt, i + 1);
            } else if (p->type == VAL_INT) {
                sqlite3_bind_int64(stmt, i + 1, (sqlite3_int64)p->as.integer);
            } else if (p->type == VAL_FLOAT) {
                sqlite3_bind_double(stmt, i + 1, p->as.number);
            } else if (p->type == VAL_STR && p->as.string) {
                sqlite3_bind_text(stmt, i + 1, p->as.string, -1, SQLITE_TRANSIENT);
            } else if (p->type == VAL_NULL) {
                sqlite3_bind_null(stmt, i + 1);
            } else if (p->type == VAL_BOOL) {
                sqlite3_bind_int(stmt, i + 1, p->as.boolean ? 1 : 0);
            } else {
                char* s = val_to_string(p);
                sqlite3_bind_text(stmt, i + 1, s ? s : "", -1, SQLITE_TRANSIENT);
                free(s);
            }
        }
    }

    Value* rows = val_list_new();
    int col_count = sqlite3_column_count(stmt);

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        Value* row = val_map_new();
        for (int c = 0; c < col_count; c++) {
            const char* colname = sqlite3_column_name(stmt, c);
            if (!colname) continue;
            int ctype = sqlite3_column_type(stmt, c);
            Value* cell = NULL;
            switch (ctype) {
                case SQLITE_INTEGER:
                    cell = val_int((int64_t)sqlite3_column_int64(stmt, c));
                    break;
                case SQLITE_FLOAT:
                    cell = val_float(sqlite3_column_double(stmt, c));
                    break;
                case SQLITE_TEXT: {
                    const char* txt = (const char*)sqlite3_column_text(stmt, c);
                    cell = val_str(txt ? txt : "");
                    break;
                }
                case SQLITE_BLOB: {
                    /* Return as string representation */
                    int bytes = sqlite3_column_bytes(stmt, c);
                    char* buf = (char*)malloc((size_t)bytes * 2 + 1);
                    if (buf) {
                        const unsigned char* data = (const unsigned char*)sqlite3_column_blob(stmt, c);
                        for (int b = 0; b < bytes; b++)
                            snprintf(buf + b * 2, 3, "%02x", data[b]);
                        cell = val_str_own(buf);
                    } else {
                        cell = val_str("");
                    }
                    break;
                }
                case SQLITE_NULL:
                default:
                    cell = val_null();
                    break;
            }
            val_map_set(row, colname, cell);
            val_release(cell);
        }
        val_list_append(rows, row);
        val_release(row);
    }

    if (rc != SQLITE_DONE) {
        fprintf(stderr, "[sqlite] query step error: %s\n", sqlite3_errmsg(db));
    }
    sqlite3_finalize(stmt);
    return rows;
}

/* sqlite.close(db) → null */
NATIVE(sqlite_close) {
    CHECK_ARGC(sqlite.close, 1);
    sqlite3* db = sqlite_get_handle(args[0]);
    if (!db) { interp_error(interp, 0, "sqlite.close: first arg must be a sqlite db"); return NULL; }
    /* Invalidate the handle so double-close is a no-op */
    val_map_set_own(args[0], "__handle__", val_int(0));
    sqlite3_close(db);
    return val_null();
}

static void modules_register_sqlite_ns(Env* env) {
    env_define(env, "open",  val_native(mod_sqlite_open));
    env_define(env, "exec",  val_native(mod_sqlite_exec));
    env_define(env, "query", val_native(mod_sqlite_query));
    env_define(env, "close", val_native(mod_sqlite_close));
}

/* =========================================================
 * net module — TCP sockets (Winsock2 on Windows, BSD elsewhere)
 *
 * net.connect(host, port)     → map {__type__="net_sock", __fd__=int}
 * net.listen(port)            → map {__type__="net_sock", __fd__=int}
 * net.accept(server_sock)     → map {__type__="net_sock", __fd__=int}
 * net.send(sock, data)        → int (bytes sent)
 * net.recv(sock, max_bytes)   → string | null
 * net.close(sock)             → null
 * net.set_timeout(sock, ms)   → null
 * net.is_connected(sock)      → bool
 * ========================================================= */

/* Winsock2 already included at top of file on Windows. */
#ifndef _WIN32
#  include <sys/socket.h>
#  include <netinet/in.h>
#  include <netdb.h>
#  include <arpa/inet.h>
#  include <unistd.h>
#  include <fcntl.h>
#  include <sys/time.h>
#  define SOCKET int
#  define INVALID_SOCKET (-1)
#  define SOCKET_ERROR   (-1)
#  define closesocket close
#endif
/* -lws2_32 is added to build.bat for Windows */

/* One-time Winsock initialisation */
static void net_wsa_init(void) {
#ifdef _WIN32
    static int wsa_done = 0;
    if (!wsa_done) {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        wsa_done = 1;
    }
#endif
}

/* Helper: extract socket fd from a net_sock map */
static SOCKET net_get_fd(Value* v) {
    if (!v || v->type != VAL_MAP) return INVALID_SOCKET;
    Value* hv = val_map_get(v, "__fd__");
    if (!hv || hv->type != VAL_INT) return INVALID_SOCKET;
    return (SOCKET)(intptr_t)hv->as.integer;
}

/* Helper: build a net_sock map from a fd */
static Value* net_make_sock(SOCKET fd) {
    Value* m = val_map_new();
    val_map_set_own(m, "__type__", val_str("net_sock"));
    val_map_set_own(m, "__fd__",   val_int((int64_t)(intptr_t)fd));
    return m;
}

/* net.connect(host, port) → net_sock map */
NATIVE(net_connect) {
    CHECK_ARGC(net.connect, 2);
    if (args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "net.connect: host must be a string");
        return NULL;
    }
    net_wsa_init();

    const char* host = args[0]->as.string;

    /* Port can be int or string */
    char port_str[16];
    if (args[1]->type == VAL_INT) {
        snprintf(port_str, sizeof(port_str), "%" PRId64, args[1]->as.integer);
    } else if (args[1]->type == VAL_STR && args[1]->as.string) {
        snprintf(port_str, sizeof(port_str), "%s", args[1]->as.string);
    } else if (args[1]->type == VAL_FLOAT) {
        snprintf(port_str, sizeof(port_str), "%d", (int)args[1]->as.number);
    } else {
        interp_error(interp, 0, "net.connect: port must be int or string");
        return NULL;
    }

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* res = NULL;
    int rc = getaddrinfo(host, port_str, &hints, &res);
    if (rc != 0 || !res) {
        interp_error(interp, 0, "net.connect: getaddrinfo failed for %s:%s", host, port_str);
        return NULL;
    }

    SOCKET fd = INVALID_SOCKET;
    for (struct addrinfo* p = res; p; p = p->ai_next) {
        fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd == INVALID_SOCKET) continue;
        if (connect(fd, p->ai_addr, (int)p->ai_addrlen) == 0) break;
        closesocket(fd);
        fd = INVALID_SOCKET;
    }
    freeaddrinfo(res);

    if (fd == INVALID_SOCKET) {
        interp_error(interp, 0, "net.connect: could not connect to %s:%s", host, port_str);
        return NULL;
    }
    return net_make_sock(fd);
}

/* net.listen(port) → net_sock map */
NATIVE(net_listen) {
    CHECK_ARGC(net.listen, 1);
    net_wsa_init();

    int port = 0;
    if (args[0]->type == VAL_INT)        port = (int)args[0]->as.integer;
    else if (args[0]->type == VAL_FLOAT)  port = (int)args[0]->as.number;
    else if (args[0]->type == VAL_STR && args[0]->as.string)
        port = atoi(args[0]->as.string);
    else {
        interp_error(interp, 0, "net.listen: port must be an integer");
        return NULL;
    }

    SOCKET fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == INVALID_SOCKET) {
        interp_error(interp, 0, "net.listen: socket() failed");
        return NULL;
    }

    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons((unsigned short)port);

    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        closesocket(fd);
        interp_error(interp, 0, "net.listen: bind() failed on port %d", port);
        return NULL;
    }
    if (listen(fd, 10) == SOCKET_ERROR) {
        closesocket(fd);
        interp_error(interp, 0, "net.listen: listen() failed");
        return NULL;
    }
    return net_make_sock(fd);
}

/* net.accept(server_sock) → net_sock map (blocks) */
NATIVE(net_accept) {
    CHECK_ARGC(net.accept, 1);
    SOCKET srv = net_get_fd(args[0]);
    if (srv == INVALID_SOCKET) {
        interp_error(interp, 0, "net.accept: invalid server socket");
        return NULL;
    }
    struct sockaddr_in client_addr;
    int addrlen = sizeof(client_addr);
    SOCKET client = accept(srv, (struct sockaddr*)&client_addr, &addrlen);
    if (client == INVALID_SOCKET) {
        interp_error(interp, 0, "net.accept: accept() failed");
        return NULL;
    }
    return net_make_sock(client);
}

/* net.send(sock, data) → int (bytes sent) */
NATIVE(net_send) {
    CHECK_ARGC(net.send, 2);
    SOCKET fd = net_get_fd(args[0]);
    if (fd == INVALID_SOCKET) {
        interp_error(interp, 0, "net.send: invalid socket");
        return NULL;
    }
    if (args[1]->type != VAL_STR || !args[1]->as.string) {
        interp_error(interp, 0, "net.send: data must be a string");
        return NULL;
    }
    const char* data = args[1]->as.string;
    int len = (int)strlen(data);
    int sent = send(fd, data, len, 0);
    if (sent == SOCKET_ERROR) sent = 0;
    return val_int((int64_t)sent);
}

/* net.recv(sock, max_bytes) → string | null */
NATIVE(net_recv) {
    CHECK_ARGC(net.recv, 2);
    SOCKET fd = net_get_fd(args[0]);
    if (fd == INVALID_SOCKET) {
        interp_error(interp, 0, "net.recv: invalid socket");
        return NULL;
    }
    int max = 0;
    if (args[1]->type == VAL_INT)       max = (int)args[1]->as.integer;
    else if (args[1]->type == VAL_FLOAT) max = (int)args[1]->as.number;
    if (max <= 0) max = 1024;
    if (max > 1048576) max = 1048576;  /* 1 MB hard cap */

    char* buf = (char*)malloc((size_t)max + 1);
    if (!buf) {
        interp_error(interp, 0, "net.recv: out of memory");
        return NULL;
    }
    int n = recv(fd, buf, max, 0);
    if (n <= 0) {
        free(buf);
        return val_null();  /* disconnected or error */
    }
    buf[n] = '\0';
    return val_str_own(buf);
}

/* net.close(sock) → null */
NATIVE(net_close) {
    CHECK_ARGC(net.close, 1);
    SOCKET fd = net_get_fd(args[0]);
    if (fd != INVALID_SOCKET) {
        closesocket(fd);
        /* Invalidate handle so double-close is a no-op */
        val_map_set_own(args[0], "__fd__", val_int(-1));
    }
    return val_null();
}

/* net.set_timeout(sock, ms) → null */
NATIVE(net_set_timeout) {
    CHECK_ARGC(net.set_timeout, 2);
    SOCKET fd = net_get_fd(args[0]);
    if (fd == INVALID_SOCKET) {
        interp_error(interp, 0, "net.set_timeout: invalid socket");
        return NULL;
    }
    int ms = 0;
    if (args[1]->type == VAL_INT)       ms = (int)args[1]->as.integer;
    else if (args[1]->type == VAL_FLOAT) ms = (int)args[1]->as.number;
    if (ms < 0) ms = 0;

#ifdef _WIN32
    DWORD timeout_ms = (DWORD)ms;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout_ms, sizeof(timeout_ms));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeout_ms, sizeof(timeout_ms));
#else
    struct timeval tv;
    tv.tv_sec  = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
    return val_null();
}

/* net.is_connected(sock) → bool */
NATIVE(net_is_connected) {
    CHECK_ARGC(net.is_connected, 1);
    SOCKET fd = net_get_fd(args[0]);
    if (fd == INVALID_SOCKET) return val_bool(0);
    /* A zero-byte send is a lightweight liveness probe */
    int rc = send(fd, "", 0, 0);
    return val_bool(rc != SOCKET_ERROR);
}

static void modules_register_net_ns(Env* env) {
    env_define(env, "connect",      val_native(mod_net_connect));
    env_define(env, "listen",       val_native(mod_net_listen));
    env_define(env, "accept",       val_native(mod_net_accept));
    env_define(env, "send",         val_native(mod_net_send));
    env_define(env, "recv",         val_native(mod_net_recv));
    env_define(env, "close",        val_native(mod_net_close));
    env_define(env, "set_timeout",  val_native(mod_net_set_timeout));
    env_define(env, "is_connected", val_native(mod_net_is_connected));
}

/* =========================================================
 * graphics module — terminal framebuffer rendering
 * ========================================================= */

#ifdef _WIN32
#include <windows.h>
#endif

#define GFX_MAX_W 256
#define GFX_MAX_H 64

static char g_canvas_ch[GFX_MAX_H][GFX_MAX_W];
static int  g_canvas_fg[GFX_MAX_H][GFX_MAX_W];
static int  g_canvas_bg[GFX_MAX_H][GFX_MAX_W];
static int  g_canvas_w  = 80;
static int  g_canvas_h  = 24;
static int  g_cur_fg    = -1;
static int  g_cur_bg    = -1;

static void gfx_enable_ansi(void) {
#ifdef _WIN32
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (GetConsoleMode(h, &mode))
        SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
#endif
}

static void gfx_clamp(int* v, int lo, int hi) {
    if (*v < lo) *v = lo;
    if (*v > hi) *v = hi;
}

NATIVE(gfx_init) {
    int w = argc >= 1 ? ARG_INT(0) : 80;
    int h = argc >= 2 ? ARG_INT(1) : 24;
    if (w < 1) w = 1; if (w > GFX_MAX_W) w = GFX_MAX_W;
    if (h < 1) h = 1; if (h > GFX_MAX_H) h = GFX_MAX_H;
    g_canvas_w = w; g_canvas_h = h;
    for (int row = 0; row < h; row++)
        for (int col = 0; col < w; col++) {
            g_canvas_ch[row][col] = ' ';
            g_canvas_fg[row][col] = -1;
            g_canvas_bg[row][col] = -1;
        }
    gfx_enable_ansi();
    return val_null();
}

NATIVE(gfx_clear) {
    (void)interp; (void)args; (void)argc;
    for (int r = 0; r < g_canvas_h; r++)
        for (int c = 0; c < g_canvas_w; c++) {
            g_canvas_ch[r][c] = ' ';
            g_canvas_fg[r][c] = -1;
            g_canvas_bg[r][c] = -1;
        }
    return val_null();
}

NATIVE(gfx_plot) {
    CHECK_ARGC(graphics.plot, 2);
    int x = ARG_INT(0), y = ARG_INT(1);
    gfx_clamp(&x, 0, g_canvas_w-1); gfx_clamp(&y, 0, g_canvas_h-1);
    /* UTF-8 for U+2588 FULL BLOCK: \xe2\x96\x88 — store only first byte flag */
    g_canvas_ch[y][x] = '\x01'; /* sentinel: render as full block */
    g_canvas_fg[y][x] = g_cur_fg;
    g_canvas_bg[y][x] = g_cur_bg;
    return val_null();
}

NATIVE(gfx_set_char) {
    CHECK_ARGC(graphics.set_char, 3);
    int x = ARG_INT(0), y = ARG_INT(1);
    gfx_clamp(&x, 0, g_canvas_w-1); gfx_clamp(&y, 0, g_canvas_h-1);
    const char* s = args[2]->type == VAL_STR ? args[2]->as.string : " ";
    g_canvas_ch[y][x] = s[0] ? s[0] : ' ';
    g_canvas_fg[y][x] = g_cur_fg;
    g_canvas_bg[y][x] = g_cur_bg;
    return val_null();
}

NATIVE(gfx_get_char) {
    CHECK_ARGC(graphics.get_char, 2);
    int x = ARG_INT(0), y = ARG_INT(1);
    gfx_clamp(&x, 0, g_canvas_w-1); gfx_clamp(&y, 0, g_canvas_h-1);
    char buf[5] = {0};
    char ch = g_canvas_ch[y][x];
    if (ch == '\x01') { buf[0]='\xe2'; buf[1]='\x96'; buf[2]='\x88'; }
    else { buf[0] = ch ? ch : ' '; }
    return val_str(buf);
}

NATIVE(gfx_text) {
    CHECK_ARGC(graphics.text, 3);
    int x = ARG_INT(0), y = ARG_INT(1);
    const char* s = args[2]->type == VAL_STR ? args[2]->as.string : "";
    gfx_clamp(&y, 0, g_canvas_h-1);
    for (int i = 0; s[i] && x+i < g_canvas_w; i++) {
        int cx = x+i; gfx_clamp(&cx, 0, g_canvas_w-1);
        g_canvas_ch[y][cx] = s[i];
        g_canvas_fg[y][cx] = g_cur_fg;
        g_canvas_bg[y][cx] = g_cur_bg;
    }
    return val_null();
}

NATIVE(gfx_line) {
    CHECK_ARGC(graphics.line, 4);
    int x0=ARG_INT(0), y0=ARG_INT(1), x1=ARG_INT(2), y1=ARG_INT(3);
    int dx=abs(x1-x0), dy=abs(y1-y0);
    int sx=(x0<x1)?1:-1, sy=(y0<y1)?1:-1, err=dx-dy;
    for(;;) {
        int cx=x0, cy=y0;
        gfx_clamp(&cx,0,g_canvas_w-1); gfx_clamp(&cy,0,g_canvas_h-1);
        g_canvas_ch[cy][cx]='\x01'; g_canvas_fg[cy][cx]=g_cur_fg; g_canvas_bg[cy][cx]=g_cur_bg;
        if(x0==x1&&y0==y1) break;
        int e2=2*err;
        if(e2>-dy){err-=dy;x0+=sx;}
        if(e2< dx){err+=dx;y0+=sy;}
    }
    return val_null();
}

NATIVE(gfx_rect) {
    CHECK_ARGC(graphics.rect, 4);
    int x=ARG_INT(0), y=ARG_INT(1), w=ARG_INT(2), h=ARG_INT(3);
    for(int c=x;c<x+w&&c<g_canvas_w;c++) {
        int cc=c; gfx_clamp(&cc,0,g_canvas_w-1);
        if(y>=0&&y<g_canvas_h)       { g_canvas_ch[y][cc]='-';   g_canvas_fg[y][cc]=g_cur_fg; g_canvas_bg[y][cc]=g_cur_bg; }
        if(y+h-1>=0&&y+h-1<g_canvas_h){ g_canvas_ch[y+h-1][cc]='-'; g_canvas_fg[y+h-1][cc]=g_cur_fg; g_canvas_bg[y+h-1][cc]=g_cur_bg; }
    }
    for(int r=y;r<y+h&&r<g_canvas_h;r++) {
        int rr=r; gfx_clamp(&rr,0,g_canvas_h-1);
        if(x>=0&&x<g_canvas_w)       { g_canvas_ch[rr][x]='|';   g_canvas_fg[rr][x]=g_cur_fg; g_canvas_bg[rr][x]=g_cur_bg; }
        if(x+w-1>=0&&x+w-1<g_canvas_w){ g_canvas_ch[rr][x+w-1]='|'; g_canvas_fg[rr][x+w-1]=g_cur_fg; g_canvas_bg[rr][x+w-1]=g_cur_bg; }
    }
    /* corners */
    if(x>=0&&x<g_canvas_w&&y>=0&&y<g_canvas_h)             g_canvas_ch[y][x]='+';
    if(x+w-1>=0&&x+w-1<g_canvas_w&&y>=0&&y<g_canvas_h)     g_canvas_ch[y][x+w-1]='+';
    if(x>=0&&x<g_canvas_w&&y+h-1>=0&&y+h-1<g_canvas_h)     g_canvas_ch[y+h-1][x]='+';
    if(x+w-1>=0&&x+w-1<g_canvas_w&&y+h-1>=0&&y+h-1<g_canvas_h) g_canvas_ch[y+h-1][x+w-1]='+';
    return val_null();
}

NATIVE(gfx_fill_rect) {
    CHECK_ARGC(graphics.fill_rect, 4);
    int x=ARG_INT(0), y=ARG_INT(1), w=ARG_INT(2), h=ARG_INT(3);
    for(int r=y;r<y+h;r++) for(int c=x;c<x+w;c++) {
        if(r<0||r>=g_canvas_h||c<0||c>=g_canvas_w) continue;
        g_canvas_ch[r][c]='\x01'; g_canvas_fg[r][c]=g_cur_fg; g_canvas_bg[r][c]=g_cur_bg;
    }
    return val_null();
}

NATIVE(gfx_color) {
    if(argc>=1) g_cur_fg=ARG_INT(0);
    if(argc>=2) g_cur_bg=ARG_INT(1);
    return val_null();
}

NATIVE(gfx_reset_color) {
    (void)interp;(void)args;(void)argc;
    g_cur_fg=-1; g_cur_bg=-1;
    return val_null();
}

NATIVE(gfx_render) {
    (void)interp;(void)args;(void)argc;
    printf("\033[H");
    int last_fg=-2, last_bg=-2;
    for(int r=0;r<g_canvas_h;r++) {
        for(int c=0;c<g_canvas_w;c++) {
            int fg=g_canvas_fg[r][c], bg=g_canvas_bg[r][c];
            if(fg!=last_fg||bg!=last_bg) {
                printf("\033[0m");
                if(fg>=0) printf("\033[3%dm",fg%8);
                if(bg>=0) printf("\033[4%dm",bg%8);
                last_fg=fg; last_bg=bg;
            }
            char ch=g_canvas_ch[r][c];
            if(ch=='\x01') printf("\xe2\x96\x88"); /* U+2588 full block */
            else printf("%c", ch?ch:' ');
        }
        printf("\n");
    }
    printf("\033[0m");
    fflush(stdout);
    return val_null();
}

NATIVE(gfx_width)  { (void)interp;(void)args;(void)argc; return val_int(g_canvas_w); }
NATIVE(gfx_height) { (void)interp;(void)args;(void)argc; return val_int(g_canvas_h); }

static void modules_register_graphics_ns(Env* env) {
    env_define(env, "init",        val_native(mod_gfx_init));
    env_define(env, "clear",       val_native(mod_gfx_clear));
    env_define(env, "plot",        val_native(mod_gfx_plot));
    env_define(env, "set_char",    val_native(mod_gfx_set_char));
    env_define(env, "get_char",    val_native(mod_gfx_get_char));
    env_define(env, "text",        val_native(mod_gfx_text));
    env_define(env, "line",        val_native(mod_gfx_line));
    env_define(env, "rect",        val_native(mod_gfx_rect));
    env_define(env, "fill_rect",   val_native(mod_gfx_fill_rect));
    env_define(env, "color",       val_native(mod_gfx_color));
    env_define(env, "reset_color", val_native(mod_gfx_reset_color));
    env_define(env, "render",      val_native(mod_gfx_render));
    env_define(env, "width",       val_native(mod_gfx_width));
    env_define(env, "height",      val_native(mod_gfx_height));
}

/* =========================================================
 * modules_load — main entry point called by interpreter ND_IMPORT
 * ========================================================= */

int modules_load(struct Interpreter* interp, Env* env, const char* module_name,
                 const char* names[], int name_count,
                 char error_msg[256]) {
    /* -----------------------------------------------------------------------
     * Selective from-import:  from X import a, b, c
     *
     * When name_count > 0, load the full module into a temporary isolated env,
     * then copy only the requested names into the caller's real env.
     * Names that don't exist in the module are silently skipped (same as CPython).
     * --------------------------------------------------------------------- */
    if (name_count > 0) {
        Env* temp_env = env_new(NULL);
        int ok = modules_load(interp, temp_env, module_name, NULL, 0, error_msg);
        if (!ok) { env_release(temp_env); return 0; }
        for (int i = 0; i < name_count; i++) {
            Value* v = env_get(temp_env, names[i]);
            if (v) {
                /* env_define retains v; v is a borrowed ref from temp_env —
                 * it stays valid because temp_env is still alive.           */
                env_define(env, names[i], v);
            }
        }
        env_release(temp_env);
        return 1;
    }

    if (strcmp(module_name, "neural") == 0) {
        modules_register_neural(env);
        env_define(env, "neural", module_to_map(modules_register_neural_ns));
        return 1;
    }
    if (strcmp(module_name, "math") == 0) {
        modules_register_math(env);
        modules_register_math_extra(env);
        env_define(env, "math", module_to_map(modules_register_math_ns));
        return 1;
    }
    if (strcmp(module_name, "random") == 0) {
        modules_register_random(env);
        /* Save the flat random() function before the namespace map overwrites it */
        Value* rand_fn = env_get(env, "random");
        if (rand_fn) val_retain(rand_fn);
        env_define(env, "random", module_to_map(modules_register_random_ns_full));
        /* Restore: expose the flat float-returning function as rand() so that
         * both random() and random.random() work after 'import random'. */
        if (rand_fn) {
            env_define(env, "rand", rand_fn);
            val_release(rand_fn);
        }
        return 1;
    }
    if (strcmp(module_name, "io") == 0) {
        modules_register_io(env);
        env_define(env, "io", module_to_map(modules_register_io));
        return 1;
    }
    if (strcmp(module_name, "cortex") == 0) {
        modules_register_cortex(env);
        env_define(env, "cortex", module_to_map(modules_register_cortex_ns));
        return 1;
    }
    if (strcmp(module_name, "federation") == 0) {
        modules_register_federation(env);
        return 1;
    }
    if (strcmp(module_name, "os") == 0) {
        env_define(env, "os", module_to_map(modules_register_os_ns));
        return 1;
    }
    if (strcmp(module_name, "json") == 0) {
        env_define(env, "json", module_to_map(modules_register_json_ns));
        return 1;
    }
    if (strcmp(module_name, "http") == 0) {
        env_define(env, "http", module_to_map(modules_register_http_ns));
        return 1;
    }
    if (strcmp(module_name, "thread") == 0) {
        modules_register_thread(env);
        env_define(env, "thread", module_to_map(modules_register_thread_ns));
        return 1;
    }
    /* STYLE-3 fix: accept both "tensor" and "spectra.tensor" */
    if (strcmp(module_name, "tensor") == 0 ||
        strcmp(module_name, "spectra.tensor") == 0) {
        env_define(env, "tensor", module_to_map(modules_register_tensor_ns));
        return 1;
    }
    /* Accept both "memory" and "spectra.memory" */
    if (strcmp(module_name, "memory") == 0 ||
        strcmp(module_name, "spectra.memory") == 0) {
        env_define(env, "memory", module_to_map(modules_register_memory_ns));
        return 1;
    }
    /* datetime, path, regex, result — new Wave 6 modules */
    if (strcmp(module_name, "datetime") == 0 ||
        strcmp(module_name, "spectra.datetime") == 0) {
        env_define(env, "datetime", module_to_map(modules_register_datetime_ns));
        return 1;
    }
    if (strcmp(module_name, "path") == 0 ||
        strcmp(module_name, "spectra.path") == 0) {
        env_define(env, "path", module_to_map(modules_register_path_ns));
        return 1;
    }
    if (strcmp(module_name, "regex") == 0 ||
        strcmp(module_name, "spectra.regex") == 0) {
        env_define(env, "regex", module_to_map(modules_register_regex_ns));
        return 1;
    }
    if (strcmp(module_name, "result") == 0 ||
        strcmp(module_name, "spectra.result") == 0) {
        env_define(env, "result", module_to_map(modules_register_result_ns));
        /* Also register result helpers globally so users can write `ok(x)`
         * without prefixing `result.ok(x)`. */
        modules_register_result_global(env);
        return 1;
    }
    if (strcmp(module_name, "quantum") == 0 ||
        strcmp(module_name, "spectra.quantum") == 0) {
        modules_register_quantum_ns(env);
        env_define(env, "quantum", module_to_map(modules_register_quantum_ns));
        return 1;
    }
    if (strcmp(module_name, "keyring") == 0 ||
        strcmp(module_name, "spectra.keyring") == 0) {
        env_define(env, "keyring", module_to_map(modules_register_keyring_ns));
        return 1;
    }
    if (strcmp(module_name, "trust") == 0 ||
        strcmp(module_name, "spectra.trust") == 0) {
        env_define(env, "trust", module_to_map(modules_register_trust_ns));
        return 1;
    }
    if (strcmp(module_name, "collections") == 0 ||
        strcmp(module_name, "spectra.collections") == 0) {
        env_define(env, "collections", module_to_map(modules_register_collections_ns));
        return 1;
    }
    if (strcmp(module_name, "csv") == 0 ||
        strcmp(module_name, "spectra.csv") == 0) {
        env_define(env, "csv", module_to_map(modules_register_csv_ns));
        return 1;
    }
    if (strcmp(module_name, "sqlite") == 0 ||
        strcmp(module_name, "spectra.sqlite") == 0) {
        env_define(env, "sqlite", module_to_map(modules_register_sqlite_ns));
        return 1;
    }
    if (strcmp(module_name, "net") == 0 ||
        strcmp(module_name, "spectra.net") == 0) {
        env_define(env, "net", module_to_map(modules_register_net_ns));
        return 1;
    }
    if (strcmp(module_name, "testing") == 0 ||
        strcmp(module_name, "spectra.testing") == 0 ||
        strcmp(module_name, "test") == 0 ||
        strcmp(module_name, "spectra.test") == 0) {
        modules_register_test(env);
        /* Bind under both the requested name and "testing" */
        const char* bind_name = (strcmp(module_name, "test") == 0 ||
                                 strcmp(module_name, "spectra.test") == 0)
                                ? "testing" : module_name;
        env_define(env, bind_name, module_to_map(modules_register_test_ns));
        env_define(env, "testing", module_to_map(modules_register_test_ns));
        return 1;
    }

    if (strcmp(module_name, "graphics") == 0 ||
        strcmp(module_name, "spectra.graphics") == 0) {
        env_define(env, "graphics", module_to_map(modules_register_graphics_ns));
        return 1;
    }

    if (strcmp(module_name, "profiler") == 0 ||
        strcmp(module_name, "spectra.profiler") == 0) {
        env_define(env, "profiler", module_to_map(modules_register_profiler_ns));
        return 1;
    }

    if (strcmp(module_name, "bytes") == 0 ||
        strcmp(module_name, "spectra.bytes") == 0) {
        env_define(env, "bytes", module_to_map(modules_register_bytes_ns));
        return 1;
    }

    if (strcmp(module_name, "xml") == 0 ||
        strcmp(module_name, "spectra.xml") == 0) {
        env_define(env, "xml", module_to_map(modules_register_xml_ns));
        return 1;
    }

    if (strcmp(module_name, "html") == 0 ||
        strcmp(module_name, "spectra.html") == 0) {
        env_define(env, "html", module_to_map(modules_register_html_ns));
        return 1;
    }

    /* Try loading from file: <module_name>.sp in current directory */
    char path[512];
    snprintf(path, sizeof(path), "%s.sp", module_name);
    FILE* f = fopen(path, "rb");
    if (!f && interp && interp->source_dir[0]) {
        /* Try <source_dir>/<module>.sp — resolves relative imports next to the
         * running source file (e.g. self_hosted/ modules). */
        snprintf(path, sizeof(path), "%s/%s.sp", interp->source_dir, module_name);
        f = fopen(path, "rb");
    }
    if (!f) {
        /* Try ~/.spectra/lib/<module>.sp */
        const char* home = getenv("USERPROFILE");
        if (!home) home = getenv("HOME");
        if (home) {
            snprintf(path, sizeof(path), "%s/.spectra/lib/%s.sp", home, module_name);
            f = fopen(path, "rb");
        }
    }
    if (!f) {
        /* B.3: Try spm packages directory:
         *   1. <packages_dir>/<module>/<module>.sp
         *   2. <packages_dir>/<module>/index.sp
         *   3. <packages_dir>/<module>/main.sp
         */
        char pkg_base[512];
#ifdef _WIN32
        const char* appdata = getenv("APPDATA");
        snprintf(pkg_base, sizeof(pkg_base), "%s\\spectra\\packages\\%s",
                 appdata ? appdata : ".", module_name);
        /* Candidate paths */
        char c1[600], c2[600], c3[600];
        snprintf(c1, sizeof(c1), "%s\\%s.sp",    pkg_base, module_name);
        snprintf(c2, sizeof(c2), "%s\\index.sp",  pkg_base);
        snprintf(c3, sizeof(c3), "%s\\main.sp",   pkg_base);
#else
        const char* home2 = getenv("HOME");
        snprintf(pkg_base, sizeof(pkg_base), "%s/.spectra/packages/%s",
                 home2 ? home2 : ".", module_name);
        char c1[600], c2[600], c3[600];
        snprintf(c1, sizeof(c1), "%s/%s.sp",    pkg_base, module_name);
        snprintf(c2, sizeof(c2), "%s/index.sp",  pkg_base);
        snprintf(c3, sizeof(c3), "%s/main.sp",   pkg_base);
#endif
        f = fopen(c1, "rb");
        if (!f) f = fopen(c2, "rb");
        if (!f) f = fopen(c3, "rb");
        if (f) {
            /* Determine which path was opened — use last successful path variable.
             * We overwrite `path` with the matched candidate for the error message. */
            if (!f) { /* unreachable — just ensures path is set correctly */ }
            else {
                /* Re-stat to get the right path string in `path` for error messages.
                 * (We already have the open handle; just record the path.) */
                fclose(f);
                f = fopen(c1, "rb");
                if (f) { strncpy(path, c1, sizeof(path) - 1); path[sizeof(path)-1] = '\0'; }
                else {
                    f = fopen(c2, "rb");
                    if (f) { strncpy(path, c2, sizeof(path) - 1); path[sizeof(path)-1] = '\0'; }
                    else {
                        f = fopen(c3, "rb");
                        if (f) { strncpy(path, c3, sizeof(path) - 1); path[sizeof(path)-1] = '\0'; }
                    }
                }
            }
        }
    }
    if (f) {
        /* ── Module cache hit ──────────────────────────────────────────────
         * If a parent (or sibling) interpreter already loaded this .sp file,
         * reuse its VAL_MAP.  This is the fix for the double-import crash:
         *
         *   outer.sp: import pos; import miner
         *   miner.sp: import pos   ← without the cache, env_copy_to later
         *                            overwrites outer's valid pos module with
         *                            the sub's version, whose closures point
         *                            to a sub-sub-interp env freed when the
         *                            sub is torn down — UAF on the next call.
         *
         * With the shared cache both imports resolve to the same VAL_MAP
         * object, so env_copy_to is a harmless same-pointer overwrite. */
        fclose(f);   /* we may not need to read — check cache first */
        if (interp && interp->module_cache) {
            Value* cached = val_map_get(interp->module_cache, module_name);
            if (cached) {
                /* Re-bind the cached module map AND re-export its public names
                 * into env so bare `pos_tag(...)` calls still work. */
                env_define(env, module_name, cached);
                if (cached->type == VAL_MAP) {
                    SpectMap* m = cached->as.map;
                    for (int bi2 = 0; bi2 < m->count; bi2++) {
                        if (m->entries[bi2].key)
                            env_define(env, m->entries[bi2].key, m->entries[bi2].val);
                    }
                }
                return 1;
            }
        }

        /* Cache miss: open the file and parse+run it as before. */
        f = fopen(path, "rb");
        if (!f) { snprintf(error_msg, 256, "cannot reopen '%.200s'", path); return 0; }

        /* Read entire file */
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        if (sz < 0) { fclose(f); snprintf(error_msg, 256, "cannot stat '%.200s'", path); return 0; }
        rewind(f);
        char* src = (char*)malloc((size_t)sz + 1);
        if (!src) { fclose(f); snprintf(error_msg, 256, "out of memory loading '%.200s'", path); return 0; }
        size_t got = fread(src, 1, (size_t)sz, f);
        src[got] = '\0';
        fclose(f);

        Lexer* lex = lexer_new(src);
        if (!lexer_tokenize(lex)) {
            snprintf(error_msg, 256, "lex error in module '%.60s': %.160s", module_name, lex->error_msg);
            lexer_free(lex);
            free(src);
            return 0;
        }
        Parser* par = parser_new(lex->tokens, lex->tok_count);
        ASTNode* prog = parser_parse(par);
        parser_free(par);
        lexer_free(lex);
        free(src);
        if (!prog) {
            snprintf(error_msg, 256, "parse error in module '%s'", module_name);
            return 0;
        }
        Interpreter* sub = interp_new();
        /* Share the parent's module cache with the sub-interpreter.
         * This is the core of the double-import fix: when miner.sp does
         * `import pos`, the sub checks the shared cache (already populated
         * by the outer script's `import pos`), returns the SAME VAL_MAP,
         * and env_copy_to later overwrites parent_env's pos entry with the
         * identical pointer — a harmless no-op. */
        if (interp && interp->module_cache) {
            val_release(sub->module_cache);
            sub->module_cache = val_retain(interp->module_cache);
        }
        interp_run(sub, prog);
        env_copy_to(sub->globals, env);

        /* Register module as a VAL_MAP so callers can use module.name syntax.
         * Build the map from sub->globals before we free the sub-interpreter. */
        {
            Value* mod_map = val_map_new();
            for (int bi = 0; bi < ENV_BUCKETS; bi++) {
                EnvEntry* ent = sub->globals->buckets[bi];
                while (ent) {
                    val_map_set(mod_map, ent->key, ent->val);
                    ent = ent->next;
                }
            }
            env_define(env, module_name, mod_map);
            /* Populate the cache so subsequent imports of this module
             * (from other sub-interpreters) reuse this map. */
            if (interp && interp->module_cache)
                val_map_set(interp->module_cache, module_name, mod_map);
            val_release(mod_map);
        }

        /* Lifetime fix (LOGIC-12 / CRASH-8): VAL_FUNCs copied out of sub->globals
         * have `body` pointers into `prog` and `closure` pointers into
         * sub->globals.  If we free either, those VAL_FUNCs become invalid and
         * subsequent calls walk freed memory.  Park them on the caller's
         * interpreter so they live as long as anything that might reference
         * them. */
        if (interp) {
            /* Retain sub->globals (closure target for any imported function),
             * then release sub.  env_retain bumps the refcount so the env
             * survives interp_free's env_release.  Once on the retention list,
             * it'll be released when the caller's interp_free runs. */
            interp_retain_module_env(interp, sub->globals);
            interp_retain_module_ast(interp, prog);
            /* Bubble up any module lifetimes the sub itself accumulated (the
             * modules THIS module imported).  Without this, freeing `sub` below
             * releases the nested module's env/AST while the caller still holds
             * closures into them -- the two-level .sp import crash. */
            interp_adopt_module_retentions(interp, sub);
            interp_free(sub);
        } else {
            /* No caller interpreter to park the module's lifetime on.  We still
             * must keep sub->globals AND `prog` alive: VAL_FUNCs copied into
             * `env` (and the module map) hold closure pointers into sub->globals
             * and body pointers into `prog`.  interp_free(sub) below calls
             * env_release(sub->globals); with refcount 1 that frees the env and
             * leaves every imported closure dangling — a use-after-free on the
             * next call, NOT the "safe leak" the old comment claimed.  Bump the
             * refcount so the env (and its values) deliberately leak instead.
             * `prog` is likewise intentionally not node_free'd. */
            env_retain(sub->globals);
            interp_free(sub);
            (void)prog;
        }
        return 1;
    }

    snprintf(error_msg, 256, "unknown module '%s'", module_name);
    return 0;
}
