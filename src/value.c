#define SPECTRA_STRING_INTERN 1

#include "value.h"
#include "bigint.h"
#include "env.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <inttypes.h>

/* F.5: Mutex protecting the string intern table so parallel threads
 * can safely create short strings concurrently. */
#if defined(__MINGW32__) || defined(__linux__)
#include <pthread.h>
#define SPECTRA_HAVE_PTHREADS 1
static pthread_mutex_t g_intern_mutex = PTHREAD_MUTEX_INITIALIZER;
#define INTERN_LOCK()    pthread_mutex_lock(&g_intern_mutex)
#define INTERN_UNLOCK()  pthread_mutex_unlock(&g_intern_mutex)
#else
#define SPECTRA_HAVE_PTHREADS 0
#define INTERN_LOCK()    ((void)0)
#define INTERN_UNLOCK()  ((void)0)
#endif

/* =========================================================
 * String intern table (F.4 — revised to fix O(n²) crash)
 *
 * Original design: fixed 256 buckets, entries never freed.
 * Problem: creating ~hundreds of thousands of unique short strings
 *   (e.g. dict keys "k0".."k1999999") gave average chain length ~5700,
 *   turning each intern lookup into an O(n) scan → O(n²) overall,
 *   plus ~165 MB of permanently pinned Values → OOM crash at ~735k inserts.
 *
 * Fix 1 — RESIZE: table grows from 256 to up to 131072 buckets at 2/3
 *   load factor (power-of-2, rehash on grow).  Keeps average chain ≤ 1.5
 *   through the first ~87k entries; O(1) amortized lookup.
 *
 * Fix 2 — CAP: once intern_size hits INTERN_MAX_TOTAL (65536) we stop
 *   inserting new entries.  Lookups for already-interned strings still
 *   work; new strings get a fresh non-deduplicated alloc.  This bounds
 *   the table's memory to ~65k × (24 + 112 + ~8) ≈ 9 MB and prevents
 *   runaway retention.
 *
 * Rationale for the cap value (65536): interning is valuable for repeated
 *   identifiers, format strings, and small vocabularies.  Millions of
 *   unique runtime-built strings ("k0".."k1999999") will never hit the
 *   cache — interning them is pure waste.  65k covers every realistic
 *   program's repeated-string vocabulary with room to spare.
 * ========================================================= */

#ifdef SPECTRA_STRING_INTERN

#define INTERN_MAX_LEN    32
#define INTERN_CAP_INIT  256u    /* initial bucket count — must be power of 2 */
#define INTERN_MAX_TOTAL 65536   /* stop interning after this many unique strings */

typedef struct InternEntry {
    char*               s;    /* points into v->as.string; same lifetime */
    Value*              v;    /* cached Value*; table holds one ref */
    struct InternEntry* next;
} InternEntry;

/* Dynamic table — starts NULL, lazily initialised on first use */
static InternEntry** intern_table = NULL;
static unsigned int  intern_cap   = 0;
static long long     intern_hits   = 0;
static long long     intern_misses = 0;
static long long     intern_size   = 0;

/* Hash with explicit cap (always power-of-2 → bitwise AND) */
static unsigned int intern_hash_n(const char* s, unsigned int cap) {
    unsigned int h = 5381u;
    while (*s) h = h * 33u ^ (unsigned char)*s++;
    return h & (cap - 1u);
}

/* Lazy init — called under INTERN_LOCK. */
static void intern_ensure_init(void) {
    if (intern_table) return;
    intern_table = (InternEntry**)calloc(INTERN_CAP_INIT, sizeof(InternEntry*));
    intern_cap   = intern_table ? INTERN_CAP_INIT : 0u;
}

/* Grow the table by 2× if load > 2/3.  Called under INTERN_LOCK.
 * Stops at 131072 buckets (amortised O(1) well before that). */
static void intern_maybe_grow(void) {
    if (!intern_table || intern_cap >= 131072u) return;
    if ((unsigned long long)intern_size * 3u < (unsigned long long)intern_cap * 2u) return;

    unsigned int         newcap = intern_cap * 2u;
    InternEntry**        newtbl = (InternEntry**)calloc(newcap, sizeof(InternEntry*));
    if (!newtbl) return; /* OOM — keep old table; chains grow but don't crash */

    /* Rehash all existing entries into the new table */
    for (unsigned int b = 0; b < intern_cap; b++) {
        InternEntry* e = intern_table[b];
        while (e) {
            InternEntry* nxt = e->next;
            unsigned int nb  = intern_hash_n(e->s, newcap);
            e->next   = newtbl[nb];
            newtbl[nb] = e;
            e = nxt;
        }
    }
    free(intern_table);
    intern_table = newtbl;
    intern_cap   = newcap;
}

/* Check if a Value* pointer is in the intern table (used by val_free). */
static int intern_is_cached(Value* v) {
    if (!v || v->type != VAL_STR || !v->as.string) return 0;
    if (strlen(v->as.string) > INTERN_MAX_LEN) return 0;
    if (!intern_table || intern_cap == 0) return 0;
    unsigned int bucket = intern_hash_n(v->as.string, intern_cap);
    for (InternEntry* e = intern_table[bucket]; e; e = e->next) {
        if (e->v == v) return 1;
    }
    return 0;
}

/* Called from val_intern_stats builtin */
void val_intern_get_stats(long long* hits, long long* misses, long long* size) {
    *hits   = intern_hits;
    *misses = intern_misses;
    *size   = intern_size;
}

#endif /* SPECTRA_STRING_INTERN */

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

/* Wrap a BigInt (taking ownership).  Collapses to a plain VAL_INT when the
 * value fits in int64 so small results never carry bignum overhead and equality
 * with literals stays trivial — meaning any surviving VAL_BIGINT is, by
 * construction, too large for int64. */
Value* val_bigint(BigInt* b) {
    if (!b) return val_int(0);
    if (bigint_fits_i64(b)) {
        int64_t n = bigint_to_i64(b);
        bigint_free(b);
        return val_int(n);
    }
    Value* v = val_alloc(VAL_BIGINT);
    v->as.bignum = b;
    return v;
}

Value* val_float(double f) {
    Value* v = val_alloc(VAL_FLOAT);
    v->as.number = f;
    return v;
}

Value* val_str(const char* s) {
#ifdef SPECTRA_STRING_INTERN
    if (s && strlen(s) <= INTERN_MAX_LEN) {
        INTERN_LOCK();
        intern_ensure_init();
        if (intern_table && intern_cap > 0) {
            unsigned int bucket = intern_hash_n(s, intern_cap);
            /* Cache hit — return retained reference */
            for (InternEntry* e = intern_table[bucket]; e; e = e->next) {
                if (strcmp(e->s, s) == 0) {
                    intern_hits++;
                    Value* cached = val_retain(e->v);
                    INTERN_UNLOCK();
                    return cached;
                }
            }
            /* Cache miss */
            intern_misses++;
            /* Only insert if we haven't hit the cap — past INTERN_MAX_TOTAL
             * unique strings the table would just waste memory on entries that
             * will never be hit again (all strings are unique). */
            if (intern_size < INTERN_MAX_TOTAL) {
                intern_maybe_grow(); /* resize before inserting if needed */
                /* Recompute bucket after potential resize */
                bucket = intern_hash_n(s, intern_cap);
                Value* v = val_alloc(VAL_STR);
                v->as.string = strdup(s);
                if (!v->as.string) {
                    INTERN_UNLOCK();
                    fprintf(stderr, "SPECTRA: out of memory in val_str\n");
                    exit(1);
                }
                val_retain(v); /* table holds one reference */
                InternEntry* entry = (InternEntry*)malloc(sizeof(InternEntry));
                if (entry) {
                    entry->s          = v->as.string;
                    entry->v          = v;
                    entry->next       = intern_table[bucket];
                    intern_table[bucket] = entry;
                    intern_size++;
                } else {
                    val_release(v); /* OOM on entry — drop table ref, return plain */
                }
                INTERN_UNLOCK();
                return v;
            }
        }
        INTERN_UNLOCK();
        /* Fell through: cap exceeded or table init failed — plain alloc */
    }
#endif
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

Value* val_list_new(void) {
    Value* v = (Value*)calloc(1, sizeof(Value));
    v->type = VAL_LIST;
    v->ref_count = 1;
    SpectList* lst = (SpectList*)calloc(1, sizeof(SpectList));
    lst->capacity = 8;
    lst->items = (Value**)malloc(8 * sizeof(Value*));
    lst->length = 0;
    v->as.list = lst;
    return v;
}

Value* val_map_new(void) {
    Value* v = (Value*)calloc(1, sizeof(Value));
    v->type = VAL_MAP;
    v->ref_count = 1;
    SpectMap* m = (SpectMap*)calloc(1, sizeof(SpectMap));
    m->capacity = 8;
    m->entries = (SpectMapEntry*)calloc(8, sizeof(SpectMapEntry));
    m->count = 0;
    m->index_cap = 16;
    m->index = (int*)calloc(16, sizeof(int));
    if (!m->index) m->index_cap = 0;   /* fall back to linear scan on OOM */
    v->as.map = m;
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

Value* val_spread_sentinel(Value* list) {
    Value* v = val_alloc(VAL_SPREAD_SENTINEL);
    v->as.spread_list = val_retain(list);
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
#ifdef SPECTRA_REFCOUNT_DEBUG
    if (v->ref_count == -424242 || v->ref_count <= 0) {
        fprintf(stderr, "[REFBUG] %s type=%d",
            v->ref_count == -424242 ? "RELEASE-OF-FREED" : "over-release", (int)v->type);
        if (v->type == VAL_INT)   fprintf(stderr, " int=%lld", (long long)v->as.integer);
        if (v->type == VAL_FLOAT) fprintf(stderr, " flt=%g", v->as.number);
        if (v->type == VAL_STR)   fprintf(stderr, " str=\"%.20s\"", v->as.string ? v->as.string : "");
        if (v->type == VAL_USERDATA) fprintf(stderr, " udtag=%s ptr=%p", v->as.userdata.tag, v->as.userdata.ptr);
        if (v->type == VAL_STRUCT_INSTANCE) fprintf(stderr, " struct=%s", v->as.instance.type_name);
        fprintf(stderr, " (rc=%d) ptr=%p\n", v->ref_count, (void*)v);
        fflush(stderr);
        if (v->ref_count == -424242) return;  /* poisoned/freed — do not touch */
    }
#endif
    v->ref_count--;
    if (v->ref_count <= 0) {
#ifdef SPECTRA_STRING_INTERN
        /* Interned strings are permanent — reset ref_count to 1 and keep alive */
        if (v->type == VAL_STR && intern_is_cached(v)) {
            v->ref_count = 1;
            return;
        }
#endif
        val_free(v);
    }
}

static void val_free(Value* v) {
    if (!v) return;

    switch (v->type) {
        case VAL_STR:
            free(v->as.string);
            break;

        case VAL_BIGINT:
            bigint_free(v->as.bignum);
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

        case VAL_LIST: {
            SpectList* lst = v->as.list;
            for (int i = 0; i < lst->length; i++)
                val_release(lst->items[i]);
            free(lst->items);
            free(lst);
            break;
        }
        case VAL_MAP: {
            SpectMap* m = v->as.map;
            for (int i = 0; i < m->count; i++) {
                free(m->entries[i].key);
                val_release(m->entries[i].val);
            }
            free(m->entries);
            free(m->index);
            free(m);
            break;
        }

        case VAL_SPREAD_SENTINEL:
            val_release(v->as.spread_list);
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

#ifdef SPECTRA_REFCOUNT_DEBUG
    v->ref_count = -424242;   /* poison + intentional leak so double-free is caught */
    return;
#endif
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
        case VAL_BIGINT: {
            char* s = bigint_to_string(v->as.bignum);
            printf("%s", s);
            free(s);
            break;
        }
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
        case VAL_LIST: {
            SpectList* lst = v->as.list;
            printf("[");
            for (int i = 0; i < lst->length; i++) {
                if (i > 0) printf(", ");
                val_print(lst->items[i]);
            }
            printf("]");
            break;
        }
        case VAL_MAP: {
            SpectMap* m = v->as.map;
            printf("{");
            int first = 1;
            for (int i = 0; i < m->count; i++) {
                if (!m->entries[i].key) continue;
                if (!first) printf(", ");
                first = 0;
                printf("%s: ", m->entries[i].key);
                val_print(m->entries[i].val);
            }
            printf("}");
            break;
        }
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
            char* buf = (char*)malloc(64);
            if (buf) snprintf(buf, 64, "%" PRId64, v->as.integer);
            return buf;
        }

        case VAL_BIGINT:
            return bigint_to_string(v->as.bignum);

        case VAL_FLOAT: {
            char* buf = (char*)malloc(64);
            if (buf) {
                snprintf(buf, 64, "%g", v->as.number);
                /* Ensure floats always show a decimal point so tostr(0.0) → "0.0" */
                if (strchr(buf, '.') == NULL && strchr(buf, 'e') == NULL
                        && strchr(buf, 'n') == NULL && strchr(buf, 'i') == NULL) {
                    size_t len = strlen(buf);
                    if (len + 2 < 64) { buf[len] = '.'; buf[len+1] = '0'; buf[len+2] = '\0'; }
                }
            }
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
            char* buf = (char*)malloc(64);
            if (buf) snprintf(buf, 64, "<func %s>", v->as.func.name);
            return buf;
        }

        case VAL_NATIVE:
            return strdup("<native fn>");

        case VAL_STRUCT_INSTANCE: {
            char* buf = (char*)malloc(64);
            if (buf) snprintf(buf, 64, "<%s>", v->as.instance.type_name);
            return buf;
        }

        case VAL_USERDATA: {
            char* buf = (char*)malloc(64);
            if (buf) snprintf(buf, 64, "<%s>", v->as.userdata.tag);
            return buf;
        }

        case VAL_LIST: {
            SpectList* lst = v->as.list;
            /* Build "[a, b, c]" using a growable buffer */
            size_t cap = 64;
            char* buf = (char*)malloc(cap);
            size_t len = 0;
            buf[len++] = '[';
            for (int i = 0; i < lst->length; i++) {
                if (i > 0) {
                    if (len + 2 >= cap) { cap *= 2; buf = (char*)realloc(buf, cap); }
                    buf[len++] = ','; buf[len++] = ' ';
                }
                char* item = val_to_string(lst->items[i]);
                size_t item_len = strlen(item);
                while (len + item_len + 2 >= cap) { cap *= 2; buf = (char*)realloc(buf, cap); }
                memcpy(buf + len, item, item_len);
                len += item_len;
                free(item);
            }
            if (len + 2 >= cap) { cap += 4; buf = (char*)realloc(buf, cap); }
            buf[len++] = ']';
            buf[len] = '\0';
            return buf;
        }

        case VAL_MAP: {
            SpectMap* m = v->as.map;
            size_t cap = 64;
            char* buf = (char*)malloc(cap);
            size_t len = 0;
            buf[len++] = '{';
            int first = 1;
            for (int i = 0; i < m->count; i++) {
                if (!m->entries[i].key) continue;
                if (!first) {
                    if (len + 2 >= cap) { cap *= 2; buf = (char*)realloc(buf, cap); }
                    buf[len++] = ','; buf[len++] = ' ';
                }
                first = 0;
                size_t klen = strlen(m->entries[i].key);
                while (len + klen + 3 >= cap) { cap *= 2; buf = (char*)realloc(buf, cap); }
                memcpy(buf + len, m->entries[i].key, klen);
                len += klen;
                buf[len++] = ':'; buf[len++] = ' ';
                char* vstr = val_to_string(m->entries[i].val);
                size_t vlen = strlen(vstr);
                while (len + vlen + 2 >= cap) { cap *= 2; buf = (char*)realloc(buf, cap); }
                memcpy(buf + len, vstr, vlen);
                len += vlen;
                free(vstr);
            }
            if (len + 2 >= cap) { cap += 4; buf = (char*)realloc(buf, cap); }
            buf[len++] = '}';
            buf[len] = '\0';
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
        case VAL_BIGINT: return !bigint_is_zero(v->as.bignum);   /* a live bignum is never zero, but be explicit */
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
    /* bignum vs float: compare as doubles (lossy but consistent with int<->float).
     * bignum vs int can never be equal (a bignum never fits in int64), so the
     * type-mismatch return below correctly yields 0 for that pair. */
    if (a->type == VAL_BIGINT && b->type == VAL_FLOAT)
        return bigint_to_double(a->as.bignum) == b->as.number;
    if (a->type == VAL_FLOAT && b->type == VAL_BIGINT)
        return a->as.number == bigint_to_double(b->as.bignum);

    if (a->type != b->type) return 0;

    switch (a->type) {
        case VAL_INT:    return a->as.integer == b->as.integer;
        case VAL_BIGINT: return bigint_cmp(a->as.bignum, b->as.bignum) == 0;
        case VAL_FLOAT:  return a->as.number  == b->as.number;
        case VAL_STR:    return strcmp(a->as.string, b->as.string) == 0;
        case VAL_BOOL:   return a->as.boolean == b->as.boolean;
        case VAL_NULL:   return 1;  /* null == null */
        case VAL_SPECT:  return spect_eq(a->as.spect, b->as.spect);
        case VAL_LIST: {
            if (b->type != VAL_LIST) return 0;
            if (a->as.list->length != b->as.list->length) return 0;
            for (int i = 0; i < (int)a->as.list->length; i++)
                if (!val_equal(a->as.list->items[i], b->as.list->items[i])) return 0;
            return 1;
        }
        case VAL_MAP:
            return (a == b);  /* identity equality for maps */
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
        case VAL_BIGINT:          return "int";   /* transparent: bignum is just a big int to users */
        case VAL_FLOAT:           return "float";
        case VAL_STR:             return "str";
        case VAL_BOOL:            return "bool";
        case VAL_NULL:            return "null";
        case VAL_ARRAY:           return "array";
        case VAL_MATRIX:          return "matrix";
        case VAL_LIST:            return "list";
        case VAL_MAP:             return "map";
        case VAL_FUNC:            return "func";
        case VAL_NATIVE:          return "native";
        case VAL_STRUCT_INSTANCE:  return "struct_instance";
        case VAL_USERDATA:         return "userdata";
        case VAL_SPREAD_SENTINEL:  return "<spread>";
        default:                   return "<unknown-type>";
    }
}

/* =========================================================
 * List operations
 * ========================================================= */

void val_list_append(Value* list, Value* item) {
    SpectList* lst = list->as.list;
    if (lst->length >= lst->capacity) {
        lst->capacity = lst->capacity * 2;
        lst->items = (Value**)realloc(lst->items, (size_t)lst->capacity * sizeof(Value*));
    }
    lst->items[lst->length++] = val_retain(item);
}

/* Append + release the caller's reference. For the common idiom
 * val_list_append(lst, val_int(x)) where the freshly-constructed value would
 * otherwise leak (append retains its own ref, leaving the constructor's ref
 * count==1 dangling). */
void val_list_append_own(Value* list, Value* item) {
    val_list_append(list, item);
    val_release(item);
}

Value* val_list_get(Value* list, int idx) {
    SpectList* lst = list->as.list;
    if (idx < 0) idx = lst->length + idx;
    if (idx < 0 || idx >= lst->length) return NULL;
    return lst->items[idx];
}

void val_list_set(Value* list, int idx, Value* item) {
    SpectList* lst = list->as.list;
    if (idx < 0 || idx >= lst->length) return;
    val_release(lst->items[idx]);
    lst->items[idx] = val_retain(item);
}

void val_list_insert(Value* list, int idx, Value* item) {
    SpectList* lst = list->as.list;
    if (idx < 0) idx = 0;
    if (idx > lst->length) idx = lst->length;
    if (lst->length >= lst->capacity) {
        lst->capacity = lst->capacity * 2;
        lst->items = (Value**)realloc(lst->items, (size_t)lst->capacity * sizeof(Value*));
    }
    memmove(&lst->items[idx + 1], &lst->items[idx], (size_t)(lst->length - idx) * sizeof(Value*));
    lst->items[idx] = val_retain(item);
    lst->length++;
}

Value* val_list_pop(Value* list) {
    SpectList* lst = list->as.list;
    if (lst->length == 0) return val_null();
    Value* v = lst->items[--lst->length]; /* caller owns this ref */
    return v;
}

Value* val_list_pop_at(Value* list, int idx) {
    SpectList* lst = list->as.list;
    if (idx < 0 || idx >= lst->length) return val_null();
    Value* v = lst->items[idx];
    memmove(&lst->items[idx], &lst->items[idx + 1], (size_t)(lst->length - idx - 1) * sizeof(Value*));
    lst->length--;
    return v; /* caller owns */
}

int val_list_contains(Value* list, Value* item) {
    SpectList* lst = list->as.list;
    for (int i = 0; i < lst->length; i++)
        if (val_equal(lst->items[i], item)) return 1;
    return 0;
}

void val_list_extend(Value* dest, Value* src) {
    SpectList* s = src->as.list;
    for (int i = 0; i < s->length; i++)
        val_list_append(dest, s->items[i]);
}

void val_list_reverse(Value* list) {
    SpectList* lst = list->as.list;
    for (int i = 0, j = lst->length - 1; i < j; i++, j--) {
        Value* tmp = lst->items[i];
        lst->items[i] = lst->items[j];
        lst->items[j] = tmp;
    }
}

/* =========================================================
 * Map operations
 * ========================================================= */

/* Like val_map_set, but takes ownership of `val` — releases the caller's
 * reference after storing. Use for the common `val_map_set(m, k, val_X(...))`
 * idiom where the freshly-created value is anonymous; the plain form leaks it
 * (val_map_set retains its OWN reference, leaving the caller's ref=1 dangling). */
void val_map_set_own(Value* map, const char* key, Value* val) {
    val_map_set(map, key, val);
    val_release(val);
}

/* =========================================================
 * Map hash index (open addressing, linear probing).
 *
 * The index is a side table over the insertion-ordered `entries` array: it
 * maps key-hash -> (entry_index + 1), giving O(1) average lookup/insert/dedup
 * while `entries` still preserves iteration order.  Because slots hold integer
 * positions (not pointers), realloc of `entries` never invalidates the index.
 * Delete compacts `entries` (shifting positions), so it rebuilds the index.
 * ========================================================= */
static uint32_t spm_hash(const char* s) {
    uint32_t h = 2166136261u;                       /* FNV-1a, 32-bit */
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return h;
}

/* Insert entry index `ei` into the index. Caller guarantees a free slot exists. */
static void spm_index_put(SpectMap* m, int ei) {
    uint32_t mask = (uint32_t)m->index_cap - 1u;
    uint32_t h = spm_hash(m->entries[ei].key) & mask;
    while (m->index[h] != 0) h = (h + 1u) & mask;
    m->index[h] = ei + 1;
}

/* Rebuild the index at `new_cap` (power of two) from the live entries. */
static void spm_reindex(SpectMap* m, int new_cap) {
    free(m->index);
    m->index_cap = new_cap;
    m->index = (int*)calloc((size_t)new_cap, sizeof(int));
    if (!m->index) { m->index_cap = 0; return; }    /* degrade to linear scan */
    for (int i = 0; i < m->count; i++)
        if (m->entries[i].key) spm_index_put(m, i);
}

/* Return the entry index for `key`, or -1. Linear-scan fallback if no index. */
static int spm_find(SpectMap* m, const char* key) {
    if (m->index && m->index_cap > 0) {
        uint32_t mask = (uint32_t)m->index_cap - 1u;
        uint32_t h = spm_hash(key) & mask;
        while (m->index[h] != 0) {
            int ei = m->index[h] - 1;
            if (m->entries[ei].key && strcmp(m->entries[ei].key, key) == 0)
                return ei;
            h = (h + 1u) & mask;
        }
        return -1;
    }
    for (int i = 0; i < m->count; i++)
        if (m->entries[i].key && strcmp(m->entries[i].key, key) == 0)
            return i;
    return -1;
}

void val_map_set(Value* map, const char* key, Value* val) {
    SpectMap* m = map->as.map;
    /* update existing — O(1) via the index */
    int ei = spm_find(m, key);
    if (ei >= 0) {
        val_release(m->entries[ei].val);
        m->entries[ei].val = val_retain(val);
        return;
    }
    /* insert new */
    if (m->count >= m->capacity) {
        int new_cap = m->capacity * 2;
        SpectMapEntry* ne = (SpectMapEntry*)realloc(m->entries, (size_t)new_cap * sizeof(SpectMapEntry));
        if (!ne) return;   /* OOM — drop the insert rather than NULL-deref/crash */
        m->entries = ne;
        m->capacity = new_cap;
    }
    int idx = m->count;
    m->entries[idx].key = (char*)malloc(strlen(key) + 1);
    strcpy(m->entries[idx].key, key);
    m->entries[idx].val = val_retain(val);
    m->count++;
    /* Keep the index load factor below ~2/3; grow (and rebuild) or just insert. */
    if (m->index_cap == 0 || m->count * 3 >= m->index_cap * 2)
        spm_reindex(m, m->index_cap < 16 ? 16 : m->index_cap * 2);
    else
        spm_index_put(m, idx);
}

Value* val_map_get(Value* map, const char* key) {
    SpectMap* m = map->as.map;
    int ei = spm_find(m, key);
    return ei >= 0 ? m->entries[ei].val : NULL;
}

int val_map_has(Value* map, const char* key) {
    return val_map_get(map, key) != NULL;
}

void val_map_delete(Value* map, const char* key) {
    SpectMap* m = map->as.map;
    int i = spm_find(m, key);
    if (i < 0) return;
    free(m->entries[i].key);
    val_release(m->entries[i].val);
    /* shift remaining entries down, then rebuild the index (positions shifted) */
    memmove(&m->entries[i], &m->entries[i+1], (size_t)(m->count - i - 1) * sizeof(SpectMapEntry));
    m->count--;
    spm_reindex(m, m->index_cap > 0 ? m->index_cap : 16);
}

Value* val_map_keys(Value* map) {
    SpectMap* m = map->as.map;
    Value* lst = val_list_new();
    for (int i = 0; i < m->count; i++) {
        if (!m->entries[i].key) continue;
        Value* k = val_str(m->entries[i].key);
        val_list_append(lst, k);
        val_release(k);
    }
    return lst;
}

Value* val_map_values(Value* map) {
    SpectMap* m = map->as.map;
    Value* lst = val_list_new();
    for (int i = 0; i < m->count; i++) {
        if (!m->entries[i].key) continue;
        val_list_append(lst, m->entries[i].val);
    }
    return lst;
}

int val_map_len(Value* map) {
    return map->as.map->count;
}
