/* mod_bytes.c — packed numeric arrays, raw byte buffers, binary file I/O,
 *               struct-style pack/unpack, and (Windows) memory mapping.
 *
 * P0 critical-path primitives for the 10M-edge graph algebra: Specton arrays
 * carry too much per-element overhead and JSON persistence is too slow, so we
 * expose flat malloc'd float32/int32 arrays and raw byte buffers backed by
 * VAL_USERDATA.
 *
 * SPECTRA has NO method dispatch on userdata, so the public API is
 * FUNCTION-style:  bytes.set(arr, i, x)  — never  arr.set(i, x).
 *
 * Userdata tags:
 *   "f32arr"  -> BytesArr*  (kind = BARR_F32)
 *   "i32arr"  -> BytesArr*  (kind = BARR_I32)
 *   "buffer"  -> BytesBuf*  (raw bytes; possibly a memory-mapped view)
 */

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

#include "mod_bytes.h"
#include "interpreter.h"
#include "value.h"
#include "env.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

/* Compression libraries — detected at build time via -DSPECTRA_HAVE_ZLIB /
 * -DSPECTRA_HAVE_BZ2.  build.bat probes for the headers and sets the flags. */
#ifdef SPECTRA_HAVE_ZLIB
#  include <zlib.h>
#endif
#ifdef SPECTRA_HAVE_BZ2
#  include <bzlib.h>
#endif

/* 64-bit-safe seek/tell.  Plain fseek/ftell use 32-bit `long` on Windows, which
 * caps streaming at 2 GB; _fseeki64/_ftelli64 lift that for the common case. */
#ifdef _WIN32
#  define SP_FSEEK(f, off, whence) _fseeki64((f), (long long)(off), (whence))
#  define SP_FTELL(f)              ((int64_t)_ftelli64(f))
#else
#  define SP_FSEEK(f, off, whence) fseek((f), (long)(off), (whence))
#  define SP_FTELL(f)              ((int64_t)ftell(f))
#endif

/* =========================================================
 * Shared helper macros (same style as builtins.c / modules.c)
 * ========================================================= */

#define NATIVE(name) static Value* mod_##name(Interpreter* interp, Value** args, int argc)

#define CHECK_ARGC(fn, n) \
    do { if (argc < (n)) { \
        interp_error(interp, 0, "%s expects %d arg(s)", #fn, (n)); \
        return NULL; \
    } } while(0)

#define ARG_INT(i) \
    (args[i]->type == VAL_INT   ? (int64_t)args[i]->as.integer \
   : args[i]->type == VAL_FLOAT ? (int64_t)args[i]->as.number  \
   : args[i]->type == VAL_BOOL  ? (int64_t)args[i]->as.boolean \
   : 0)

#define ARG_FLOAT(i) \
    (args[i]->type == VAL_FLOAT ? args[i]->as.number          \
   : args[i]->type == VAL_INT   ? (double)args[i]->as.integer \
   : args[i]->type == VAL_BOOL  ? (double)args[i]->as.boolean \
   : 0.0)

/* =========================================================
 * Backing structs
 * ========================================================= */

typedef enum { BARR_F32 = 0, BARR_I32 = 1 } BArrKind;

typedef struct {
    BArrKind kind;
    int      len;
    void*    data;   /* float* (BARR_F32) or int32_t* (BARR_I32) */
} BytesArr;

typedef struct {
    unsigned char* data;   /* the bytes (owned, or a mapped view) */
    size_t         len;
    int            mapped;  /* 1 if data is a memory-mapped view */
#ifdef _WIN32
    HANDLE         hFile;   /* file handle    (mapped only) */
    HANDLE         hMap;    /* mapping handle (mapped only) */
#endif
} BytesBuf;

/* ── Destructors ───────────────────────────────────────── */

static void barr_free(void* p) {
    BytesArr* a = (BytesArr*)p;
    if (!a) return;
    free(a->data);
    free(a);
}

static void bbuf_free(void* p) {
    BytesBuf* b = (BytesBuf*)p;
    if (!b) return;
    if (b->mapped) {
#ifdef _WIN32
        if (b->data) UnmapViewOfFile(b->data);
        if (b->hMap)  CloseHandle(b->hMap);
        if (b->hFile && b->hFile != INVALID_HANDLE_VALUE) CloseHandle(b->hFile);
#endif
    } else {
        free(b->data);
    }
    free(b);
}

/* ── Type-checking accessors ───────────────────────────── */

/* Return the BytesArr* if v is an f32arr/i32arr, else NULL. */
static BytesArr* as_barr(Value* v) {
    if (!v || v->type != VAL_USERDATA) return NULL;
    if (strcmp(v->as.userdata.tag, "f32arr") == 0 ||
        strcmp(v->as.userdata.tag, "i32arr") == 0)
        return (BytesArr*)v->as.userdata.ptr;
    return NULL;
}

static BytesArr* as_f32(Value* v) {
    if (!v || v->type != VAL_USERDATA) return NULL;
    if (strcmp(v->as.userdata.tag, "f32arr") != 0) return NULL;
    return (BytesArr*)v->as.userdata.ptr;
}

static BytesBuf* as_buf(Value* v) {
    if (!v || v->type != VAL_USERDATA) return NULL;
    if (strcmp(v->as.userdata.tag, "buffer") != 0) return NULL;
    return (BytesBuf*)v->as.userdata.ptr;
}

/* Allocate a BytesArr userdata of the given kind, zero-filled. */
static Value* make_barr(Interpreter* interp, BArrKind kind, int n) {
    if (n < 0) n = 0;
    BytesArr* a = (BytesArr*)malloc(sizeof(BytesArr));
    if (!a) { interp_error(interp, 0, "bytes: out of memory"); return NULL; }
    a->kind = kind;
    a->len  = n;
    size_t elem = (kind == BARR_F32) ? sizeof(float) : sizeof(int32_t);
    a->data = (n > 0) ? calloc((size_t)n, elem) : calloc(1, elem);
    if (!a->data) { free(a); interp_error(interp, 0, "bytes: out of memory"); return NULL; }
    return val_userdata(a, kind == BARR_F32 ? "f32arr" : "i32arr", barr_free);
}

/* Allocate a raw buffer userdata (owned, zero-filled). data not yet set when n==0. */
static Value* make_buf_owned(Interpreter* interp, const unsigned char* src, size_t n) {
    BytesBuf* b = (BytesBuf*)calloc(1, sizeof(BytesBuf));
    if (!b) { interp_error(interp, 0, "bytes: out of memory"); return NULL; }
    b->len    = n;
    b->mapped = 0;
    b->data   = (unsigned char*)malloc(n ? n : 1);
    if (!b->data) { free(b); interp_error(interp, 0, "bytes: out of memory"); return NULL; }
    if (src && n) memcpy(b->data, src, n);
    else memset(b->data, 0, n ? n : 1);
    return val_userdata(b, "buffer", bbuf_free);
}

/* =========================================================
 * Packed arrays
 * ========================================================= */

NATIVE(bytes_f32arr) {
    CHECK_ARGC(bytes.f32arr, 1);
    return make_barr(interp, BARR_F32, (int)ARG_INT(0));
}

NATIVE(bytes_i32arr) {
    CHECK_ARGC(bytes.i32arr, 1);
    return make_barr(interp, BARR_I32, (int)ARG_INT(0));
}

NATIVE(bytes_len) {
    CHECK_ARGC(bytes.len, 1);
    BytesArr* a = as_barr(args[0]);
    if (!a) { interp_error(interp, 0, "bytes.len: arg must be f32arr/i32arr"); return NULL; }
    return val_int((int64_t)a->len);
}

NATIVE(bytes_get) {
    CHECK_ARGC(bytes.get, 2);
    BytesArr* a = as_barr(args[0]);
    if (!a) { interp_error(interp, 0, "bytes.get: arg must be f32arr/i32arr"); return NULL; }
    int64_t i = ARG_INT(1);
    if (i < 0 || i >= a->len) {
        interp_error(interp, 0, "bytes.get: index %lld out of range [0,%d)",
                     (long long)i, a->len);
        return NULL;
    }
    if (a->kind == BARR_F32)
        return val_float((double)((float*)a->data)[i]);
    return val_int((int64_t)((int32_t*)a->data)[i]);
}

NATIVE(bytes_set) {
    CHECK_ARGC(bytes.set, 3);
    BytesArr* a = as_barr(args[0]);
    if (!a) { interp_error(interp, 0, "bytes.set: arg must be f32arr/i32arr"); return NULL; }
    int64_t i = ARG_INT(1);
    if (i < 0 || i >= a->len) {
        interp_error(interp, 0, "bytes.set: index %lld out of range [0,%d)",
                     (long long)i, a->len);
        return NULL;
    }
    if (a->kind == BARR_F32)
        ((float*)a->data)[i] = (float)ARG_FLOAT(2);
    else
        ((int32_t*)a->data)[i] = (int32_t)ARG_INT(2);
    return val_retain(args[0]);
}

NATIVE(bytes_fill) {
    CHECK_ARGC(bytes.fill, 2);
    BytesArr* a = as_barr(args[0]);
    if (!a) { interp_error(interp, 0, "bytes.fill: arg must be f32arr/i32arr"); return NULL; }
    if (a->kind == BARR_F32) {
        float v = (float)ARG_FLOAT(1);
        float* d = (float*)a->data;
        for (int i = 0; i < a->len; i++) d[i] = v;
    } else {
        int32_t v = (int32_t)ARG_INT(1);
        int32_t* d = (int32_t*)a->data;
        for (int i = 0; i < a->len; i++) d[i] = v;
    }
    return val_retain(args[0]);
}

/* bytes.f32arr_from_list(list) → f32arr */
NATIVE(bytes_f32arr_from_list) {
    CHECK_ARGC(bytes.f32arr_from_list, 1);
    if (args[0]->type != VAL_LIST) {
        interp_error(interp, 0, "bytes.f32arr_from_list: arg must be a list");
        return NULL;
    }
    SpectList* lst = args[0]->as.list;
    Value* v = make_barr(interp, BARR_F32, lst->length);
    if (!v) return NULL;
    BytesArr* a = (BytesArr*)v->as.userdata.ptr;
    float* d = (float*)a->data;
    for (int i = 0; i < lst->length; i++) {
        Value* e = lst->items[i];
        d[i] = (e && e->type == VAL_FLOAT) ? (float)e->as.number
             : (e && e->type == VAL_INT)   ? (float)e->as.integer
             : (e && e->type == VAL_BOOL)  ? (float)e->as.boolean
             : 0.0f;
    }
    return v;
}

/* bytes.i32arr_from_list(list) → i32arr */
NATIVE(bytes_i32arr_from_list) {
    CHECK_ARGC(bytes.i32arr_from_list, 1);
    if (args[0]->type != VAL_LIST) {
        interp_error(interp, 0, "bytes.i32arr_from_list: arg must be a list");
        return NULL;
    }
    SpectList* lst = args[0]->as.list;
    Value* v = make_barr(interp, BARR_I32, lst->length);
    if (!v) return NULL;
    BytesArr* a = (BytesArr*)v->as.userdata.ptr;
    int32_t* d = (int32_t*)a->data;
    for (int i = 0; i < lst->length; i++) {
        Value* e = lst->items[i];
        d[i] = (e && e->type == VAL_INT)   ? (int32_t)e->as.integer
             : (e && e->type == VAL_FLOAT) ? (int32_t)e->as.number
             : (e && e->type == VAL_BOOL)  ? (int32_t)e->as.boolean
             : 0;
    }
    return v;
}

/* bytes.from_list(list) — infer f32arr if any element is a float, else i32arr */
NATIVE(bytes_from_list) {
    CHECK_ARGC(bytes.from_list, 1);
    if (args[0]->type != VAL_LIST) {
        interp_error(interp, 0, "bytes.from_list: arg must be a list");
        return NULL;
    }
    SpectList* lst = args[0]->as.list;
    int any_float = 0;
    for (int i = 0; i < lst->length; i++) {
        if (lst->items[i] && lst->items[i]->type == VAL_FLOAT) { any_float = 1; break; }
    }
    return any_float ? mod_bytes_f32arr_from_list(interp, args, argc)
                     : mod_bytes_i32arr_from_list(interp, args, argc);
}

/* bytes.to_list(arr) → VAL_LIST of elements */
NATIVE(bytes_to_list) {
    CHECK_ARGC(bytes.to_list, 1);
    BytesArr* a = as_barr(args[0]);
    if (!a) { interp_error(interp, 0, "bytes.to_list: arg must be f32arr/i32arr"); return NULL; }
    Value* lst = val_list_new();
    if (a->kind == BARR_F32) {
        float* d = (float*)a->data;
        for (int i = 0; i < a->len; i++) {
            Value* e = val_float((double)d[i]);
            val_list_append(lst, e);
            val_release(e);
        }
    } else {
        int32_t* d = (int32_t*)a->data;
        for (int i = 0; i < a->len; i++) {
            Value* e = val_int((int64_t)d[i]);
            val_list_append(lst, e);
            val_release(e);
        }
    }
    return lst;
}

/* bytes.dot_f32(a, b) → float32 dot product (hot path — tight scalar loop) */
NATIVE(bytes_dot_f32) {
    CHECK_ARGC(bytes.dot_f32, 2);
    BytesArr* a = as_f32(args[0]);
    BytesArr* b = as_f32(args[1]);
    if (!a || !b) { interp_error(interp, 0, "bytes.dot_f32: both args must be f32arr"); return NULL; }
    if (a->len != b->len) {
        interp_error(interp, 0, "bytes.dot_f32: length mismatch (%d vs %d)", a->len, b->len);
        return NULL;
    }
    const float* x = (const float*)a->data;
    const float* y = (const float*)b->data;
    int n = a->len;
    double acc = 0.0;   /* accumulate in double to limit rounding drift */
    for (int i = 0; i < n; i++) acc += (double)x[i] * (double)y[i];
    return val_float(acc);
}

/* bytes.scale_f32(arr, s) → multiply all elements by s in place, return arr */
NATIVE(bytes_scale_f32) {
    CHECK_ARGC(bytes.scale_f32, 2);
    BytesArr* a = as_f32(args[0]);
    if (!a) { interp_error(interp, 0, "bytes.scale_f32: arg must be f32arr"); return NULL; }
    float s = (float)ARG_FLOAT(1);
    float* d = (float*)a->data;
    for (int i = 0; i < a->len; i++) d[i] *= s;
    return val_retain(args[0]);
}

/* bytes.add_f32(a, b) → new f32arr with elementwise a+b */
NATIVE(bytes_add_f32) {
    CHECK_ARGC(bytes.add_f32, 2);
    BytesArr* a = as_f32(args[0]);
    BytesArr* b = as_f32(args[1]);
    if (!a || !b) { interp_error(interp, 0, "bytes.add_f32: both args must be f32arr"); return NULL; }
    if (a->len != b->len) {
        interp_error(interp, 0, "bytes.add_f32: length mismatch (%d vs %d)", a->len, b->len);
        return NULL;
    }
    Value* v = make_barr(interp, BARR_F32, a->len);
    if (!v) return NULL;
    float* d = (float*)((BytesArr*)v->as.userdata.ptr)->data;
    const float* x = (const float*)a->data;
    const float* y = (const float*)b->data;
    for (int i = 0; i < a->len; i++) d[i] = x[i] + y[i];
    return v;
}

/* =========================================================
 * Raw byte buffer
 * ========================================================= */

NATIVE(bytes_buffer) {
    CHECK_ARGC(bytes.buffer, 1);
    int64_t n = ARG_INT(0);
    if (n < 0) n = 0;
    return make_buf_owned(interp, NULL, (size_t)n);
}

NATIVE(bytes_blen) {
    CHECK_ARGC(bytes.blen, 1);
    BytesBuf* b = as_buf(args[0]);
    if (!b) { interp_error(interp, 0, "bytes.blen: arg must be a buffer"); return NULL; }
    return val_int((int64_t)b->len);
}

NATIVE(bytes_byte_at) {
    CHECK_ARGC(bytes.byte_at, 2);
    BytesBuf* b = as_buf(args[0]);
    if (!b) { interp_error(interp, 0, "bytes.byte_at: first arg must be a buffer"); return NULL; }
    int64_t i = ARG_INT(1);
    if (i < 0 || (size_t)i >= b->len) {
        interp_error(interp, 0, "bytes.byte_at: index %lld out of range [0,%zu)",
                     (long long)i, b->len);
        return NULL;
    }
    return val_int((int64_t)b->data[i]);
}

/* bytes.byte_set(buf, idx, value) — write one byte (0..255) at idx. */
NATIVE(bytes_byte_set) {
    CHECK_ARGC(bytes.byte_set, 3);
    BytesBuf* b = as_buf(args[0]);
    if (!b) { interp_error(interp, 0, "bytes.byte_set: first arg must be a buffer"); return NULL; }
    int64_t i = ARG_INT(1);
    int64_t v = ARG_INT(2);
    if (i < 0 || (size_t)i >= b->len) {
        interp_error(interp, 0, "bytes.byte_set: index %lld out of range [0,%zu)",
                     (long long)i, b->len);
        return NULL;
    }
    if (v < 0 || v > 255) {
        interp_error(interp, 0, "bytes.byte_set: value %lld out of range [0,255]",
                     (long long)v);
        return NULL;
    }
    b->data[i] = (unsigned char)v;
    return val_null();
}

/* bytes.byte_copy(dst, dst_off, src, src_off, n) — fast block copy from
 * one buffer to another.  Both must be buffer userdata. */
NATIVE(bytes_byte_copy) {
    CHECK_ARGC(bytes.byte_copy, 5);
    BytesBuf* dst = as_buf(args[0]);
    BytesBuf* src = as_buf(args[2]);
    if (!dst) { interp_error(interp, 0, "bytes.byte_copy: dst must be a buffer"); return NULL; }
    if (!src) { interp_error(interp, 0, "bytes.byte_copy: src must be a buffer"); return NULL; }
    int64_t doff = ARG_INT(1);
    int64_t soff = ARG_INT(3);
    int64_t n    = ARG_INT(4);
    if (doff < 0 || soff < 0 || n < 0) {
        interp_error(interp, 0, "bytes.byte_copy: negative offset or length"); return NULL;
    }
    if ((size_t)(doff + n) > dst->len) {
        interp_error(interp, 0, "bytes.byte_copy: dst range exceeds buffer"); return NULL;
    }
    if ((size_t)(soff + n) > src->len) {
        interp_error(interp, 0, "bytes.byte_copy: src range exceeds buffer"); return NULL;
    }
    memcpy(dst->data + doff, src->data + soff, (size_t)n);
    return val_null();
}

/* =========================================================
 * String <-> bytes  (UTF-8 byte sequence, not codepoint)
 * ========================================================= */

/* bytes.from_str(s) → buffer holding the UTF-8 bytes of s */
NATIVE(bytes_from_str) {
    CHECK_ARGC(bytes.from_str, 1);
    if (args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "bytes.from_str: arg must be a string");
        return NULL;
    }
    const char* s = args[0]->as.string;
    size_t n = strlen(s);
    return make_buf_owned(interp, (const unsigned char*)s, n);
}

/* bytes.to_str(buf, off, n) → string built from n bytes starting at off.
 *   off and n are optional; default: whole buffer.
 * The buffer is treated as UTF-8 bytes.  No validation -- caller is
 * responsible for handing in a valid sequence. */
NATIVE(bytes_to_str) {
    if (argc < 1 || argc > 3) {
        interp_error(interp, 0, "bytes.to_str: expects 1-3 args (buf, [off, [n]])");
        return NULL;
    }
    BytesBuf* b = as_buf(args[0]);
    if (!b) { interp_error(interp, 0, "bytes.to_str: first arg must be a buffer"); return NULL; }
    int64_t off = (argc >= 2) ? ARG_INT(1) : 0;
    int64_t n   = (argc >= 3) ? ARG_INT(2) : (int64_t)b->len - off;
    if (off < 0 || n < 0 || (size_t)(off + n) > b->len) {
        interp_error(interp, 0, "bytes.to_str: slice [%lld,%lld) out of range [0,%zu)",
                     (long long)off, (long long)(off + n), b->len);
        return NULL;
    }
    char* tmp = (char*)malloc((size_t)n + 1);
    if (!tmp) { interp_error(interp, 0, "bytes.to_str: out of memory"); return NULL; }
    memcpy(tmp, b->data + off, (size_t)n);
    tmp[n] = '\0';
    return val_str_own(tmp);
}

/* =========================================================
 * Binary file I/O
 * ========================================================= */

/* bytes.read_file(path) → buffer, or null on error */
NATIVE(bytes_read_file) {
    CHECK_ARGC(bytes.read_file, 1);
    if (args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "bytes.read_file: path must be a string");
        return NULL;
    }
    FILE* f = fopen(args[0]->as.string, "rb");
    if (!f) return val_null();
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return val_null(); }
    rewind(f);
    Value* v = make_buf_owned(interp, NULL, (size_t)sz);
    if (!v) { fclose(f); return NULL; }
    BytesBuf* b = (BytesBuf*)v->as.userdata.ptr;
    size_t got = (sz > 0) ? fread(b->data, 1, (size_t)sz, f) : 0;
    fclose(f);
    b->len = got;   /* in case of short read */
    return v;
}

/* bytes.write_file(path, buf|f32arr|i32arr) → bool
 * Dumps the raw bytes of a buffer or a packed array to disk. */
NATIVE(bytes_write_file) {
    CHECK_ARGC(bytes.write_file, 2);
    if (args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "bytes.write_file: path must be a string");
        return NULL;
    }
    const void* data = NULL;
    size_t      len  = 0;
    BytesBuf* b = as_buf(args[1]);
    BytesArr* a = as_barr(args[1]);
    if (b) {
        data = b->data; len = b->len;
    } else if (a) {
        data = a->data;
        len  = (size_t)a->len * (a->kind == BARR_F32 ? sizeof(float) : sizeof(int32_t));
    } else {
        interp_error(interp, 0, "bytes.write_file: arg must be buffer/f32arr/i32arr");
        return NULL;
    }
    FILE* f = fopen(args[0]->as.string, "wb");
    if (!f) return val_bool(0);
    size_t wrote = (len > 0) ? fwrite(data, 1, len, f) : 0;
    fclose(f);
    return val_bool(wrote == len);
}

/* bytes.append_file(path, buf|f32arr|i32arr) -> bool
 * Like write_file but appends to the end of an existing file (creating it if
 * absent).  Avoids the read-whole-file-then-rewrite pattern for logs/journals. */
NATIVE(bytes_append_file) {
    CHECK_ARGC(bytes.append_file, 2);
    if (args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "bytes.append_file: path must be a string");
        return NULL;
    }
    const void* data = NULL;
    size_t      len  = 0;
    BytesBuf* b = as_buf(args[1]);
    BytesArr* a = as_barr(args[1]);
    if (b) {
        data = b->data; len = b->len;
    } else if (a) {
        data = a->data;
        len  = (size_t)a->len * (a->kind == BARR_F32 ? sizeof(float) : sizeof(int32_t));
    } else {
        interp_error(interp, 0, "bytes.append_file: arg must be buffer/f32arr/i32arr");
        return NULL;
    }
    FILE* f = fopen(args[0]->as.string, "ab");
    if (!f) return val_bool(0);
    size_t wrote = (len > 0) ? fwrite(data, 1, len, f) : 0;
    fclose(f);
    return val_bool(wrote == len);
}

/* bytes.mmap(path) → buffer (memory-mapped, read-only on Windows;
 * falls back to read_file on non-Windows or on failure). */
NATIVE(bytes_mmap) {
    CHECK_ARGC(bytes.mmap, 1);
    if (args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "bytes.mmap: path must be a string");
        return NULL;
    }
#ifdef _WIN32
    const char* path = args[0]->as.string;
    HANDLE hFile = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return mod_bytes_read_file(interp, args, argc);

    LARGE_INTEGER liSize;
    if (!GetFileSizeEx(hFile, &liSize)) {
        CloseHandle(hFile);
        return mod_bytes_read_file(interp, args, argc);
    }
    /* Zero-length files cannot be mapped — fall back. */
    if (liSize.QuadPart == 0) {
        CloseHandle(hFile);
        return mod_bytes_read_file(interp, args, argc);
    }

    HANDLE hMap = CreateFileMappingA(hFile, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!hMap) {
        CloseHandle(hFile);
        return mod_bytes_read_file(interp, args, argc);
    }
    void* view = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0);
    if (!view) {
        CloseHandle(hMap);
        CloseHandle(hFile);
        return mod_bytes_read_file(interp, args, argc);
    }

    BytesBuf* b = (BytesBuf*)calloc(1, sizeof(BytesBuf));
    if (!b) {
        UnmapViewOfFile(view); CloseHandle(hMap); CloseHandle(hFile);
        interp_error(interp, 0, "bytes.mmap: out of memory");
        return NULL;
    }
    b->data   = (unsigned char*)view;
    b->len    = (size_t)liSize.QuadPart;
    b->mapped = 1;
    b->hFile  = hFile;
    b->hMap   = hMap;
    return val_userdata(b, "buffer", bbuf_free);
#else
    /* Non-Windows: documented fallback to a plain read into an owned buffer. */
    return mod_bytes_read_file(interp, args, argc);
#endif
}

/* =========================================================
 * Streaming file I/O  (read/seek a window without loading the whole file)
 *
 * Two flavours:
 *   - bytes.read_chunked(path, off, n)  — stateless one-shot window read.
 *   - bytes.open_stream(path[, mode])   — a persistent handle you read/seek
 *     repeatedly; avoids reopening the file per chunk.
 *
 * A stream is VAL_USERDATA tagged "stream" wrapping a FILE*.  It is closed
 * explicitly via bytes.stream_close OR automatically when the handle is
 * released (the destructor below), so a leaked handle never leaks an fd.
 * ========================================================= */

typedef struct {
    FILE* f;   /* NULL once closed */
} BytesStream;

static void bstream_free(void* p) {
    BytesStream* s = (BytesStream*)p;
    if (!s) return;
    if (s->f) fclose(s->f);
    free(s);
}

static BytesStream* as_stream(Value* v) {
    if (!v || v->type != VAL_USERDATA) return NULL;
    if (strcmp(v->as.userdata.tag, "stream") != 0) return NULL;
    return (BytesStream*)v->as.userdata.ptr;
}

/* bytes.read_chunked(path, offset, n) → buffer with up to n bytes starting at
 * offset, or null if the file can't be opened.  At/after EOF the buffer is
 * empty (blen 0).  Opens, seeks, reads and closes — never loads the whole file. */
NATIVE(bytes_read_chunked) {
    CHECK_ARGC(bytes.read_chunked, 3);
    if (args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "bytes.read_chunked: path must be a string");
        return NULL;
    }
    int64_t off = ARG_INT(1);
    int64_t n   = ARG_INT(2);
    if (off < 0) { interp_error(interp, 0, "bytes.read_chunked: negative offset"); return NULL; }
    if (n   < 0) { interp_error(interp, 0, "bytes.read_chunked: negative length"); return NULL; }
    FILE* f = fopen(args[0]->as.string, "rb");
    if (!f) return val_null();
    if (off > 0 && SP_FSEEK(f, off, SEEK_SET) != 0) { fclose(f); return val_null(); }
    Value* v = make_buf_owned(interp, NULL, (size_t)n);
    if (!v) { fclose(f); return NULL; }
    BytesBuf* b = (BytesBuf*)v->as.userdata.ptr;
    size_t got = (n > 0) ? fread(b->data, 1, (size_t)n, f) : 0;
    fclose(f);
    b->len = got;   /* short read near EOF */
    return v;
}

/* bytes.file_size(path) → size in bytes, or -1 on error.  Useful as the stop
 * bound when iterating with read_chunked. */
NATIVE(bytes_file_size) {
    CHECK_ARGC(bytes.file_size, 1);
    if (args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "bytes.file_size: path must be a string");
        return NULL;
    }
    FILE* f = fopen(args[0]->as.string, "rb");
    if (!f) return val_int(-1);
    if (SP_FSEEK(f, 0, SEEK_END) != 0) { fclose(f); return val_int(-1); }
    int64_t sz = SP_FTELL(f);
    fclose(f);
    return val_int(sz);
}

/* bytes.open_stream(path[, mode]) → stream handle, or null on error.
 * mode defaults to "rb"; pass "wb"/"ab"/"rb+" for writing. */
NATIVE(bytes_open_stream) {
    CHECK_ARGC(bytes.open_stream, 1);
    if (args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "bytes.open_stream: path must be a string");
        return NULL;
    }
    const char* mode = "rb";
    if (argc >= 2 && args[1]->type == VAL_STR && args[1]->as.string)
        mode = args[1]->as.string;
    FILE* f = fopen(args[0]->as.string, mode);
    if (!f) return val_null();
    BytesStream* s = (BytesStream*)calloc(1, sizeof(BytesStream));
    if (!s) { fclose(f); interp_error(interp, 0, "bytes.open_stream: out of memory"); return NULL; }
    s->f = f;
    return val_userdata(s, "stream", bstream_free);
}

/* bytes.stream_read(stream, n) → buffer of up to n bytes from the current
 * position, which it advances.  Empty buffer (blen 0) means EOF. */
NATIVE(bytes_stream_read) {
    CHECK_ARGC(bytes.stream_read, 2);
    BytesStream* s = as_stream(args[0]);
    if (!s)     { interp_error(interp, 0, "bytes.stream_read: first arg must be a stream"); return NULL; }
    if (!s->f)  { interp_error(interp, 0, "bytes.stream_read: stream is closed"); return NULL; }
    int64_t n = ARG_INT(1);
    if (n < 0) { interp_error(interp, 0, "bytes.stream_read: negative length"); return NULL; }
    Value* v = make_buf_owned(interp, NULL, (size_t)n);
    if (!v) return NULL;
    BytesBuf* b = (BytesBuf*)v->as.userdata.ptr;
    size_t got = (n > 0) ? fread(b->data, 1, (size_t)n, s->f) : 0;
    b->len = got;
    return v;
}

/* bytes.stream_write(stream, buf|f32arr|i32arr) → int bytes written.
 * The stream must have been opened in a writable mode. */
NATIVE(bytes_stream_write) {
    CHECK_ARGC(bytes.stream_write, 2);
    BytesStream* s = as_stream(args[0]);
    if (!s)    { interp_error(interp, 0, "bytes.stream_write: first arg must be a stream"); return NULL; }
    if (!s->f) { interp_error(interp, 0, "bytes.stream_write: stream is closed"); return NULL; }
    const void* data = NULL; size_t len = 0;
    BytesBuf* b = as_buf(args[1]);
    BytesArr* a = as_barr(args[1]);
    if (b)      { data = b->data; len = b->len; }
    else if (a) { data = a->data; len = (size_t)a->len * (a->kind == BARR_F32 ? sizeof(float) : sizeof(int32_t)); }
    else { interp_error(interp, 0, "bytes.stream_write: second arg must be buffer/f32arr/i32arr"); return NULL; }
    size_t wrote = (len > 0) ? fwrite(data, 1, len, s->f) : 0;
    return val_int((int64_t)wrote);
}

/* bytes.stream_seek(stream, offset[, whence]) → new absolute position, or -1.
 * whence: 0=start (default), 1=current, 2=end. */
NATIVE(bytes_stream_seek) {
    CHECK_ARGC(bytes.stream_seek, 2);
    BytesStream* s = as_stream(args[0]);
    if (!s)    { interp_error(interp, 0, "bytes.stream_seek: first arg must be a stream"); return NULL; }
    if (!s->f) { interp_error(interp, 0, "bytes.stream_seek: stream is closed"); return NULL; }
    int64_t off = ARG_INT(1);
    int w = (argc >= 3) ? (int)ARG_INT(2) : 0;
    int whence = (w == 1) ? SEEK_CUR : (w == 2) ? SEEK_END : SEEK_SET;
    if (SP_FSEEK(s->f, off, whence) != 0) return val_int(-1);
    return val_int(SP_FTELL(s->f));
}

/* bytes.stream_tell(stream) → current byte offset. */
NATIVE(bytes_stream_tell) {
    CHECK_ARGC(bytes.stream_tell, 1);
    BytesStream* s = as_stream(args[0]);
    if (!s)    { interp_error(interp, 0, "bytes.stream_tell: arg must be a stream"); return NULL; }
    if (!s->f) { interp_error(interp, 0, "bytes.stream_tell: stream is closed"); return NULL; }
    return val_int(SP_FTELL(s->f));
}

/* bytes.stream_eof(stream) → bool (true once a read has hit end-of-file). */
NATIVE(bytes_stream_eof) {
    CHECK_ARGC(bytes.stream_eof, 1);
    BytesStream* s = as_stream(args[0]);
    if (!s) { interp_error(interp, 0, "bytes.stream_eof: arg must be a stream"); return NULL; }
    if (!s->f) return val_bool(1);
    return val_bool(feof(s->f) ? 1 : 0);
}

/* bytes.stream_close(stream) → null.  Idempotent; the destructor also closes,
 * so explicit close just releases the OS handle sooner. */
NATIVE(bytes_stream_close) {
    CHECK_ARGC(bytes.stream_close, 1);
    BytesStream* s = as_stream(args[0]);
    if (!s) { interp_error(interp, 0, "bytes.stream_close: arg must be a stream"); return NULL; }
    if (s->f) { fclose(s->f); s->f = NULL; }
    return val_null();
}

/* =========================================================
 * pack / unpack  (struct.pack style)
 *
 * fmt: optional leading '<' (little-endian, default) or '>' (big-endian),
 * then per-field width chars:
 *   B/H/I/Q = uint  8/16/32/64
 *   b/h/i/q = int   8/16/32/64
 *   f       = float32
 *   d       = float64
 * ========================================================= */

static int fmt_field_size(char c) {
    switch (c) {
        case 'B': case 'b': return 1;
        case 'H': case 'h': return 2;
        case 'I': case 'i': case 'f': return 4;
        case 'Q': case 'q': case 'd': return 8;
        default: return -1;   /* unknown */
    }
}

/* Endian-aware write of `nbytes` little-endian-source bytes from `src` into
 * `dst`. If big-endian requested, bytes are reversed.  nbytes is always 1..8
 * (validated by fmt_total_size); the clamp keeps the optimizer's object-size
 * analysis happy. */
static void put_bytes(unsigned char* dst, const unsigned char* le, int nbytes, int big) {
    if (nbytes < 1 || nbytes > 8) return;
    if (big) for (int i = 0; i < nbytes; i++) dst[i] = le[nbytes - 1 - i];
    else     for (int i = 0; i < nbytes; i++) dst[i] = le[i];
}

/* Endian-aware read: copy `nbytes` from `src` into little-endian `le`. */
static void get_bytes(const unsigned char* src, unsigned char* le, int nbytes, int big) {
    if (nbytes < 1 || nbytes > 8) return;
    if (big) for (int i = 0; i < nbytes; i++) le[i] = src[nbytes - 1 - i];
    else     for (int i = 0; i < nbytes; i++) le[i] = src[i];
}

/* Compute total byte size for a format string. Returns -1 on bad char.
 * `*body_out` is set to point past the optional endian prefix. */
static long fmt_total_size(const char* fmt, const char** body_out, int* big_out) {
    const char* p = fmt;
    int big = 0;
    if (*p == '<') { big = 0; p++; }
    else if (*p == '>') { big = 1; p++; }
    else if (*p == '=' || *p == '!' || *p == '@') {
        big = (*p == '!');   /* '!' = network/big; '='/'@' = native (treat as LE) */
        p++;
    }
    *body_out = p;
    *big_out  = big;
    long total = 0;
    for (const char* q = p; *q; q++) {
        int sz = fmt_field_size(*q);
        if (sz < 0) return -1;
        total += sz;
    }
    return total;
}

/* bytes.pack(fmt, args_list) → buffer */
NATIVE(bytes_pack) {
    CHECK_ARGC(bytes.pack, 2);
    if (args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "bytes.pack: fmt must be a string");
        return NULL;
    }
    if (args[1]->type != VAL_LIST) {
        interp_error(interp, 0, "bytes.pack: second arg must be a list of values");
        return NULL;
    }
    const char* body; int big;
    long total = fmt_total_size(args[0]->as.string, &body, &big);
    if (total < 0) {
        interp_error(interp, 0, "bytes.pack: invalid format char in '%s'", args[0]->as.string);
        return NULL;
    }
    SpectList* lst = args[1]->as.list;
    /* count fields */
    int nfields = 0;
    for (const char* q = body; *q; q++) nfields++;
    if (lst->length < nfields) {
        interp_error(interp, 0, "bytes.pack: format needs %d values, got %d",
                     nfields, lst->length);
        return NULL;
    }

    Value* vbuf = make_buf_owned(interp, NULL, (size_t)total);
    if (!vbuf) return NULL;
    BytesBuf* buf = (BytesBuf*)vbuf->as.userdata.ptr;
    unsigned char* out = buf->data;
    size_t off = 0;
    int idx = 0;

    for (const char* q = body; *q; q++, idx++) {
        Value* v = lst->items[idx];
        int sz = fmt_field_size(*q);
        unsigned char le[8];
        switch (*q) {
            case 'B': case 'b': {
                int64_t n = (v && v->type == VAL_FLOAT) ? (int64_t)v->as.number
                          : (v && v->type == VAL_INT)   ? v->as.integer
                          : (v && v->type == VAL_BOOL)  ? v->as.boolean : 0;
                uint8_t u = (uint8_t)(n & 0xFF);
                le[0] = u;
                break;
            }
            case 'H': case 'h': {
                int64_t n = (v && v->type == VAL_FLOAT) ? (int64_t)v->as.number
                          : (v && v->type == VAL_INT)   ? v->as.integer
                          : (v && v->type == VAL_BOOL)  ? v->as.boolean : 0;
                uint16_t u = (uint16_t)(n & 0xFFFF);
                le[0] = (unsigned char)(u & 0xFF);
                le[1] = (unsigned char)((u >> 8) & 0xFF);
                break;
            }
            case 'I': case 'i': {
                int64_t n = (v && v->type == VAL_FLOAT) ? (int64_t)v->as.number
                          : (v && v->type == VAL_INT)   ? v->as.integer
                          : (v && v->type == VAL_BOOL)  ? v->as.boolean : 0;
                uint32_t u = (uint32_t)(n & 0xFFFFFFFFu);
                for (int k = 0; k < 4; k++) le[k] = (unsigned char)((u >> (8 * k)) & 0xFF);
                break;
            }
            case 'Q': case 'q': {
                int64_t n = (v && v->type == VAL_FLOAT) ? (int64_t)v->as.number
                          : (v && v->type == VAL_INT)   ? v->as.integer
                          : (v && v->type == VAL_BOOL)  ? v->as.boolean : 0;
                uint64_t u = (uint64_t)n;
                for (int k = 0; k < 8; k++) le[k] = (unsigned char)((u >> (8 * k)) & 0xFF);
                break;
            }
            case 'f': {
                double d = (v && v->type == VAL_FLOAT) ? v->as.number
                         : (v && v->type == VAL_INT)   ? (double)v->as.integer
                         : (v && v->type == VAL_BOOL)  ? (double)v->as.boolean : 0.0;
                float fl = (float)d;
                uint32_t u; memcpy(&u, &fl, 4);
                for (int k = 0; k < 4; k++) le[k] = (unsigned char)((u >> (8 * k)) & 0xFF);
                break;
            }
            case 'd': {
                double d = (v && v->type == VAL_FLOAT) ? v->as.number
                         : (v && v->type == VAL_INT)   ? (double)v->as.integer
                         : (v && v->type == VAL_BOOL)  ? (double)v->as.boolean : 0.0;
                uint64_t u; memcpy(&u, &d, 8);
                for (int k = 0; k < 8; k++) le[k] = (unsigned char)((u >> (8 * k)) & 0xFF);
                break;
            }
            default: break; /* unreachable: validated above */
        }
        put_bytes(out + off, le, sz, big);
        off += (size_t)sz;
    }
    return vbuf;
}

/* bytes.unpack(fmt, buf) → list of decoded values */
NATIVE(bytes_unpack) {
    CHECK_ARGC(bytes.unpack, 2);
    if (args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "bytes.unpack: fmt must be a string");
        return NULL;
    }
    BytesBuf* buf = as_buf(args[1]);
    if (!buf) { interp_error(interp, 0, "bytes.unpack: second arg must be a buffer"); return NULL; }

    const char* body; int big;
    long total = fmt_total_size(args[0]->as.string, &body, &big);
    if (total < 0) {
        interp_error(interp, 0, "bytes.unpack: invalid format char in '%s'", args[0]->as.string);
        return NULL;
    }
    if ((size_t)total > buf->len) {
        interp_error(interp, 0, "bytes.unpack: buffer too small (need %ld, have %zu)",
                     total, buf->len);
        return NULL;
    }

    Value* lst = val_list_new();
    const unsigned char* in = buf->data;
    size_t off = 0;
    for (const char* q = body; *q; q++) {
        int sz = fmt_field_size(*q);
        unsigned char le[8] = {0};
        get_bytes(in + off, le, sz, big);
        off += (size_t)sz;
        Value* e = NULL;
        switch (*q) {
            case 'B': e = val_int((int64_t)(uint8_t)le[0]); break;
            case 'b': e = val_int((int64_t)(int8_t)le[0]);  break;
            case 'H': {
                uint16_t u = (uint16_t)(le[0] | ((uint16_t)le[1] << 8));
                e = val_int((int64_t)u); break;
            }
            case 'h': {
                uint16_t u = (uint16_t)(le[0] | ((uint16_t)le[1] << 8));
                e = val_int((int64_t)(int16_t)u); break;
            }
            case 'I': {
                uint32_t u = 0;
                for (int k = 0; k < 4; k++) u |= ((uint32_t)le[k]) << (8 * k);
                e = val_int((int64_t)u); break;
            }
            case 'i': {
                uint32_t u = 0;
                for (int k = 0; k < 4; k++) u |= ((uint32_t)le[k]) << (8 * k);
                e = val_int((int64_t)(int32_t)u); break;
            }
            case 'Q': {
                uint64_t u = 0;
                for (int k = 0; k < 8; k++) u |= ((uint64_t)le[k]) << (8 * k);
                e = val_int((int64_t)u); break;
            }
            case 'q': {
                uint64_t u = 0;
                for (int k = 0; k < 8; k++) u |= ((uint64_t)le[k]) << (8 * k);
                e = val_int((int64_t)u); break;
            }
            case 'f': {
                uint32_t u = 0;
                for (int k = 0; k < 4; k++) u |= ((uint32_t)le[k]) << (8 * k);
                float fl; memcpy(&fl, &u, 4);
                e = val_float((double)fl); break;
            }
            case 'd': {
                uint64_t u = 0;
                for (int k = 0; k < 8; k++) u |= ((uint64_t)le[k]) << (8 * k);
                double d; memcpy(&d, &u, 8);
                e = val_float(d); break;
            }
            default: e = val_null(); break;
        }
        val_list_append(lst, e);
        val_release(e);
    }
    return lst;
}

/* =========================================================
 * Decompression helpers
 * =========================================================
 *
 * Both gunzip and bunzip2 take a single "buffer" userdata, decompress it
 * into a freshly-allocated owned buffer, and return that buffer.
 *
 * Output growth strategy: start at max(4× input, 64 KiB) and double on
 * every full-buffer call so we amortise realloc over log(N) iterations.
 * The loop terminates when the decompressor signals end-of-stream.
 * ========================================================= */

/* Allocate a BytesBuf from already-owned storage (no memcpy). */
static Value* _wrap_owned(Interpreter* interp,
                          unsigned char* data, size_t len) {
    BytesBuf* b = (BytesBuf*)calloc(1, sizeof(BytesBuf));
    if (!b) {
        free(data);
        interp_error(interp, 0, "bytes: out of memory wrapping result");
        return NULL;
    }
    b->data   = data;
    b->len    = len;
    b->mapped = 0;
    return val_userdata(b, "buffer", bbuf_free);
}

/* ── bytes.gunzip(buf) → buffer  ──────────────────────────────────────────
 * Decompresses a gzip-compressed buffer.  Requires zlib (-DSPECTRA_HAVE_ZLIB).
 * windowBits=15+16 selects the gzip wrapper; plain deflate streams are NOT
 * accepted (use windowBits=15 for raw deflate). */
NATIVE(bytes_gunzip) {
    CHECK_ARGC(bytes.gunzip, 1);
#ifndef SPECTRA_HAVE_ZLIB
    (void)args;
    interp_error(interp, 0,
        "bytes.gunzip: built without zlib (recompile with -DSPECTRA_HAVE_ZLIB -lz)");
    return NULL;
#else
    BytesBuf* in = as_buf(args[0]);
    if (!in) { interp_error(interp, 0, "bytes.gunzip: arg must be a buffer"); return NULL; }

    z_stream strm;
    memset(&strm, 0, sizeof(strm));
    /* windowBits = 15+16 → accept gzip header/trailer */
    if (inflateInit2(&strm, 15 + 16) != Z_OK) {
        interp_error(interp, 0, "bytes.gunzip: inflateInit2 failed");
        return NULL;
    }

    strm.next_in  = (Bytef*)in->data;
    strm.avail_in = (uInt)in->len;

    size_t cap = in->len * 4;
    if (cap < 65536) cap = 65536;
    unsigned char* out = (unsigned char*)malloc(cap);
    if (!out) { inflateEnd(&strm); interp_error(interp, 0, "bytes.gunzip: out of memory"); return NULL; }

    size_t produced = 0;
    int    ret      = Z_OK;

    do {
        if (produced == cap) {
            size_t newcap = cap * 2;
            unsigned char* tmp = (unsigned char*)realloc(out, newcap);
            if (!tmp) {
                free(out); inflateEnd(&strm);
                interp_error(interp, 0, "bytes.gunzip: out of memory"); return NULL;
            }
            out = tmp; cap = newcap;
        }
        uInt space      = (uInt)(cap - produced);
        strm.next_out   = out + produced;
        strm.avail_out  = space;

        ret = inflate(&strm, Z_NO_FLUSH);

        if (ret == Z_STREAM_ERROR || ret == Z_DATA_ERROR ||
            ret == Z_MEM_ERROR    || ret == Z_NEED_DICT) {
            free(out); inflateEnd(&strm);
            interp_error(interp, 0, "bytes.gunzip: decompression error (zlib=%d)", ret);
            return NULL;
        }
        produced += space - strm.avail_out;
    /* Continue while inflate hasn't signalled end-of-stream.
     * Removing the `&& strm.avail_out == 0` fix: the old condition exited
     * prematurely whenever inflate returned Z_OK with remaining output space,
     * silently truncating the decompressed result. */
    } while (ret != Z_STREAM_END);

    inflateEnd(&strm);

    /* Shrink to exact size — a failed realloc just keeps the oversized buffer */
    if (produced < cap) {
        unsigned char* tmp = (unsigned char*)realloc(out, produced ? produced : 1);
        if (tmp) { out = tmp; }
    }
    return _wrap_owned(interp, out, produced);
#endif /* SPECTRA_HAVE_ZLIB */
}

/* ── bytes.bunzip2(buf) → buffer  ─────────────────────────────────────────
 * Decompresses a bzip2-compressed buffer.  Requires libbz2 (-DSPECTRA_HAVE_BZ2).
 * Text in Wikipedia .xml.bz2 / Common Crawl files expands ~8-10× before
 * compression, so the initial capacity estimate uses 8× rather than 4×. */
NATIVE(bytes_bunzip2) {
    CHECK_ARGC(bytes.bunzip2, 1);
#ifndef SPECTRA_HAVE_BZ2
    (void)args;
    interp_error(interp, 0,
        "bytes.bunzip2: built without libbz2 (recompile with -DSPECTRA_HAVE_BZ2 -lbz2)");
    return NULL;
#else
    BytesBuf* in = as_buf(args[0]);
    if (!in) { interp_error(interp, 0, "bytes.bunzip2: arg must be a buffer"); return NULL; }

    bz_stream strm;
    memset(&strm, 0, sizeof(strm));
    if (BZ2_bzDecompressInit(&strm, 0 /* verbosity */, 0 /* small */) != BZ_OK) {
        interp_error(interp, 0, "bytes.bunzip2: BZ2_bzDecompressInit failed");
        return NULL;
    }

    strm.next_in  = (char*)in->data;
    strm.avail_in = (unsigned int)in->len;

    /* Typical bzip2 expansion ratio for text/XML is 8-10×. */
    size_t cap = in->len * 8;
    if (cap < 65536) cap = 65536;
    unsigned char* out = (unsigned char*)malloc(cap);
    if (!out) {
        BZ2_bzDecompressEnd(&strm);
        interp_error(interp, 0, "bytes.bunzip2: out of memory"); return NULL;
    }

    size_t produced = 0;
    int    ret      = BZ_OK;

    do {
        if (produced == cap) {
            size_t newcap = cap * 2;
            unsigned char* tmp = (unsigned char*)realloc(out, newcap);
            if (!tmp) {
                free(out); BZ2_bzDecompressEnd(&strm);
                interp_error(interp, 0, "bytes.bunzip2: out of memory"); return NULL;
            }
            out = tmp; cap = newcap;
        }
        /* bzip2 avail_out is unsigned int — clamp to avoid overflow on huge buffers */
        unsigned int space = (cap - produced > 0x7FFFFFFFu)
                             ? 0x7FFFFFFFu
                             : (unsigned int)(cap - produced);
        strm.next_out  = (char*)(out + produced);
        strm.avail_out = space;

        ret = BZ2_bzDecompress(&strm);

        if (ret != BZ_OK && ret != BZ_STREAM_END) {
            free(out); BZ2_bzDecompressEnd(&strm);
            interp_error(interp, 0, "bytes.bunzip2: decompression error (bz2=%d)", ret);
            return NULL;
        }
        produced += space - strm.avail_out;
    /* Same fix as gunzip: continue until BZ_STREAM_END regardless of
     * avail_out, to avoid premature exit on partially-filled output buffers. */
    } while (ret != BZ_STREAM_END);

    BZ2_bzDecompressEnd(&strm);

    if (produced < cap) {
        unsigned char* tmp = (unsigned char*)realloc(out, produced ? produced : 1);
        if (tmp) { out = tmp; }
    }
    return _wrap_owned(interp, out, produced);
#endif /* SPECTRA_HAVE_BZ2 */
}

/* =========================================================
 * Registration
 * ========================================================= */

void modules_register_bytes_ns(Env* env) {
    /* packed arrays */
    env_define(env, "f32arr",           val_native(mod_bytes_f32arr));
    env_define(env, "i32arr",           val_native(mod_bytes_i32arr));
    env_define(env, "get",              val_native(mod_bytes_get));
    env_define(env, "set",              val_native(mod_bytes_set));
    env_define(env, "len",              val_native(mod_bytes_len));
    env_define(env, "fill",             val_native(mod_bytes_fill));
    env_define(env, "from_list",        val_native(mod_bytes_from_list));
    env_define(env, "f32arr_from_list", val_native(mod_bytes_f32arr_from_list));
    env_define(env, "i32arr_from_list", val_native(mod_bytes_i32arr_from_list));
    env_define(env, "to_list",          val_native(mod_bytes_to_list));
    env_define(env, "dot_f32",          val_native(mod_bytes_dot_f32));
    env_define(env, "scale_f32",        val_native(mod_bytes_scale_f32));
    env_define(env, "add_f32",          val_native(mod_bytes_add_f32));
    /* raw byte buffer */
    env_define(env, "buffer",           val_native(mod_bytes_buffer));
    env_define(env, "blen",             val_native(mod_bytes_blen));
    env_define(env, "byte_at",          val_native(mod_bytes_byte_at));
    env_define(env, "byte_set",         val_native(mod_bytes_byte_set));
    env_define(env, "byte_copy",        val_native(mod_bytes_byte_copy));
    /* string <-> bytes */
    env_define(env, "from_str",         val_native(mod_bytes_from_str));
    env_define(env, "to_str",           val_native(mod_bytes_to_str));
    /* binary file I/O */
    env_define(env, "read_file",        val_native(mod_bytes_read_file));
    env_define(env, "write_file",       val_native(mod_bytes_write_file));
    env_define(env, "append_file",      val_native(mod_bytes_append_file));
    env_define(env, "mmap",             val_native(mod_bytes_mmap));
    /* streaming file I/O */
    env_define(env, "read_chunked",     val_native(mod_bytes_read_chunked));
    env_define(env, "file_size",        val_native(mod_bytes_file_size));
    env_define(env, "open_stream",      val_native(mod_bytes_open_stream));
    env_define(env, "stream_read",      val_native(mod_bytes_stream_read));
    env_define(env, "stream_write",     val_native(mod_bytes_stream_write));
    env_define(env, "stream_seek",      val_native(mod_bytes_stream_seek));
    env_define(env, "stream_tell",      val_native(mod_bytes_stream_tell));
    env_define(env, "stream_eof",       val_native(mod_bytes_stream_eof));
    env_define(env, "stream_close",     val_native(mod_bytes_stream_close));
    /* pack / unpack */
    env_define(env, "pack",             val_native(mod_bytes_pack));
    env_define(env, "unpack",           val_native(mod_bytes_unpack));
    /* decompression */
    env_define(env, "gunzip",           val_native(mod_bytes_gunzip));
    env_define(env, "bunzip2",          val_native(mod_bytes_bunzip2));
}
