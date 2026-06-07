/* mod_stdlib.c — Standard library modules: collections, csv, test
 *
 * G.1  collections: Deque, Counter, Heap, OrderedMap
 * G.3  csv:         read, write, parse
 * G.4  test:        describe, it, expect / matcher chain
 *
 * Instance methods receive self (the map) as args[0] because the
 * constructors set __self_inject__ = true, which tells the interpreter's
 * namespace dispatch to prepend the map object to the call-arg array.
 */

#include "modules.h"
#include "interpreter.h"
#include "value.h"
#include "env.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* =========================================================
 * Shared helper macros
 * ========================================================= */

#define NATIVE(name) static Value* mod_##name(Interpreter* interp, Value** args, int argc)
#define CHECK_ARGC(fn, n) \
    do { if (argc < (n)) { \
        interp_error(interp, 0, "%s expects %d arg(s)", #fn, (n)); \
        return NULL; \
    } } while(0)

/* Shorthand to get the backing data from self (args[0]) */
#define SELF_DATA(key) (val_map_get(args[0], (key)))

/* call_func is exported from interpreter.c */
extern Value* call_func(Interpreter* interp, Value* fn, Value** args, int argc, int line);

/* =========================================================
 * G.1 — collections module
 *
 * All collections are VAL_MAP with:
 *   __self_inject__ : true   — tells dispatcher to prepend self to args
 *   __type__        : string  — type tag
 *   __data__        : VAL_LIST (or VAL_MAP for Counter) — backing storage
 *   method names    : VAL_NATIVE — dispatch functions
 *
 * Native methods receive: args[0] = self (map), args[1..] = call args.
 * ========================================================= */

/* ── Deque ──────────────────────────────────────────────────────── */

NATIVE(deque_append) {
    /* args[0]=self, args[1]=value */
    CHECK_ARGC(Deque.append, 2);
    Value* data = SELF_DATA("__data__");
    if (!data || data->type != VAL_LIST) return val_null();
    val_list_append(data, args[1]);
    return val_null();
}

NATIVE(deque_prepend) {
    /* args[0]=self, args[1]=value */
    CHECK_ARGC(Deque.prepend, 2);
    Value* data = SELF_DATA("__data__");
    if (!data || data->type != VAL_LIST) return val_null();
    val_list_insert(data, 0, args[1]);
    return val_null();
}

NATIVE(deque_pop) {
    /* args[0]=self */
    CHECK_ARGC(Deque.pop, 1);
    Value* data = SELF_DATA("__data__");
    if (!data || data->type != VAL_LIST || data->as.list->length == 0) {
        interp_error(interp, 0, "Deque.pop: deque is empty");
        return NULL;
    }
    return val_list_pop(data);
}

NATIVE(deque_popleft) {
    /* args[0]=self */
    CHECK_ARGC(Deque.popleft, 1);
    Value* data = SELF_DATA("__data__");
    if (!data || data->type != VAL_LIST || data->as.list->length == 0) {
        interp_error(interp, 0, "Deque.popleft: deque is empty");
        return NULL;
    }
    return val_list_pop_at(data, 0);
}

NATIVE(deque_len) {
    /* args[0]=self */
    CHECK_ARGC(Deque.len, 1);
    Value* data = SELF_DATA("__data__");
    if (!data || data->type != VAL_LIST) return val_int(0);
    return val_int((int64_t)data->as.list->length);
}

NATIVE(deque_peek) {
    /* args[0]=self */
    CHECK_ARGC(Deque.peek, 1);
    Value* data = SELF_DATA("__data__");
    if (!data || data->type != VAL_LIST || data->as.list->length == 0) return val_null();
    Value* item = data->as.list->items[data->as.list->length - 1];
    val_retain(item);
    return item;
}

NATIVE(collections_Deque) {
    (void)interp; (void)args; (void)argc;
    Value* d = val_map_new();
    val_map_set(d, "__self_inject__", val_bool(1));
    val_map_set(d, "__type__",        val_str("Deque"));
    val_map_set(d, "__data__",        val_list_new());
    val_map_set(d, "append",          val_native(mod_deque_append));
    val_map_set(d, "prepend",         val_native(mod_deque_prepend));
    val_map_set(d, "pop",             val_native(mod_deque_pop));
    val_map_set(d, "popleft",         val_native(mod_deque_popleft));
    val_map_set(d, "len",             val_native(mod_deque_len));
    val_map_set(d, "peek",            val_native(mod_deque_peek));
    return d;
}

/* ── Counter ────────────────────────────────────────────────────── */

/* counter.get(key) → int
   args[0]=self, args[1]=key */
NATIVE(counter_get) {
    CHECK_ARGC(Counter.get, 2);
    Value* data = SELF_DATA("__data__");
    if (!data || data->type != VAL_MAP) return val_int(0);
    char* key = val_to_string(args[1]);
    Value* cnt = val_map_get(data, key);
    free(key);
    if (!cnt || cnt->type != VAL_INT) return val_int(0);
    val_retain(cnt);
    return cnt;
}

/* counter.most_common() → [[elem, count], ...] sorted desc by count
   args[0]=self */
NATIVE(counter_most_common) {
    CHECK_ARGC(Counter.most_common, 1);
    Value* data = SELF_DATA("__data__");
    if (!data || data->type != VAL_MAP) return val_list_new();

    Value* keys_list = val_map_keys(data);
    int nkeys = keys_list->as.list->length;

    /* Build list of [key, count] pairs */
    typedef struct { char* key; int64_t cnt; } KV;
    KV* kvs = (KV*)malloc(sizeof(KV) * (size_t)(nkeys + 1));
    if (!kvs) { val_release(keys_list); return val_list_new(); }

    for (int i = 0; i < nkeys; i++) {
        Value* k = keys_list->as.list->items[i];
        Value* cnt = val_map_get(data, k->as.string);
        kvs[i].key = k->as.string;
        kvs[i].cnt = (cnt && cnt->type == VAL_INT) ? cnt->as.integer : 0;
    }

    /* Sort by count descending (insertion sort) */
    for (int i = 1; i < nkeys; i++) {
        KV tmp = kvs[i];
        int j = i - 1;
        while (j >= 0 && kvs[j].cnt < tmp.cnt) { kvs[j+1] = kvs[j]; j--; }
        kvs[j+1] = tmp;
    }

    Value* result = val_list_new();
    for (int i = 0; i < nkeys; i++) {
        Value* pair = val_list_new();
        val_list_append(pair, val_str(kvs[i].key));
        val_list_append(pair, val_int(kvs[i].cnt));
        val_list_append(result, pair);
        val_release(pair);
    }
    free(kvs);
    val_release(keys_list);
    return result;
}

NATIVE(counter_inc) {
    /* args[0]=self, args[1]=key, args[2]=amount? */
    CHECK_ARGC(Counter.inc, 2);
    Value* data = SELF_DATA("__data__");
    if (!data || data->type != VAL_MAP) return val_null();
    char* key = val_to_string(args[1]);
    int64_t amount = (argc >= 3 && args[2]->type == VAL_INT) ? args[2]->as.integer : 1;
    Value* cur = val_map_get(data, key);
    int64_t newv = (cur && cur->type == VAL_INT) ? cur->as.integer + amount : amount;
    val_map_set(data, key, val_int(newv));
    free(key);
    return val_null();
}

NATIVE(counter_keys) {
    /* args[0]=self */
    CHECK_ARGC(Counter.keys, 1);
    Value* data = SELF_DATA("__data__");
    if (!data || data->type != VAL_MAP) return val_list_new();
    return val_map_keys(data);
}

NATIVE(collections_Counter) {
    (void)interp;
    Value* c = val_map_new();
    val_map_set(c, "__self_inject__", val_bool(1));
    val_map_set(c, "__type__",        val_str("Counter"));
    Value* cdata = val_map_new();

    if (argc >= 1 && args[0]->type == VAL_LIST) {
        Value* lst = args[0];
        int n = lst->as.list->length;
        for (int i = 0; i < n; i++) {
            Value* item = lst->as.list->items[i];
            char* key = val_to_string(item);
            Value* cur = val_map_get(cdata, key);
            int64_t newv = (cur && cur->type == VAL_INT) ? cur->as.integer + 1 : 1;
            val_map_set(cdata, key, val_int(newv));
            free(key);
        }
    }

    val_map_set(c, "__data__",    cdata);
    val_release(cdata);
    val_map_set(c, "get",         val_native(mod_counter_get));
    val_map_set(c, "most_common", val_native(mod_counter_most_common));
    val_map_set(c, "inc",         val_native(mod_counter_inc));
    val_map_set(c, "keys",        val_native(mod_counter_keys));
    return c;
}

/* ── Heap (min-heap) ─────────────────────────────────────────────── */

static double heap_val_num(Value* v) {
    if (!v) return 0.0;
    if (v->type == VAL_INT)   return (double)v->as.integer;
    if (v->type == VAL_FLOAT) return v->as.number;
    return 0.0;
}

static void heap_sift_up(Value* data, int i) {
    SpectList* lst = data->as.list;
    while (i > 0) {
        int parent = (i - 1) / 2;
        if (heap_val_num(lst->items[parent]) > heap_val_num(lst->items[i])) {
            Value* tmp = lst->items[parent];
            lst->items[parent] = lst->items[i];
            lst->items[i] = tmp;
            i = parent;
        } else break;
    }
}

static void heap_sift_down(Value* data, int i) {
    SpectList* lst = data->as.list;
    int n = lst->length;
    while (1) {
        int left  = 2 * i + 1;
        int right = 2 * i + 2;
        int smallest = i;
        if (left < n && heap_val_num(lst->items[left]) < heap_val_num(lst->items[smallest]))
            smallest = left;
        if (right < n && heap_val_num(lst->items[right]) < heap_val_num(lst->items[smallest]))
            smallest = right;
        if (smallest == i) break;
        Value* tmp = lst->items[i];
        lst->items[i] = lst->items[smallest];
        lst->items[smallest] = tmp;
        i = smallest;
    }
}

NATIVE(heap_push) {
    /* args[0]=self, args[1]=value */
    CHECK_ARGC(Heap.push, 2);
    Value* data = SELF_DATA("__data__");
    if (!data || data->type != VAL_LIST) return val_null();
    val_list_append(data, args[1]);
    heap_sift_up(data, data->as.list->length - 1);
    return val_null();
}

NATIVE(heap_pop) {
    /* args[0]=self */
    CHECK_ARGC(Heap.pop, 1);
    Value* data = SELF_DATA("__data__");
    if (!data || data->type != VAL_LIST || data->as.list->length == 0) {
        interp_error(interp, 0, "Heap.pop: heap is empty");
        return NULL;
    }
    SpectList* lst = data->as.list;
    Value* min_val = lst->items[0];
    val_retain(min_val);
    Value* last = val_list_pop(data);  /* pops last item, caller owns */
    if (lst->length > 0) {
        val_release(lst->items[0]);
        lst->items[0] = last;
        heap_sift_down(data, 0);
    } else {
        val_release(last);
    }
    return min_val;
}

NATIVE(heap_peek) {
    /* args[0]=self */
    CHECK_ARGC(Heap.peek, 1);
    Value* data = SELF_DATA("__data__");
    if (!data || data->type != VAL_LIST || data->as.list->length == 0)
        return val_null();
    val_retain(data->as.list->items[0]);
    return data->as.list->items[0];
}

NATIVE(heap_len) {
    /* args[0]=self */
    CHECK_ARGC(Heap.len, 1);
    Value* data = SELF_DATA("__data__");
    if (!data || data->type != VAL_LIST) return val_int(0);
    return val_int((int64_t)data->as.list->length);
}

NATIVE(collections_Heap) {
    (void)interp; (void)args; (void)argc;
    Value* h = val_map_new();
    val_map_set(h, "__self_inject__", val_bool(1));
    val_map_set(h, "__type__",        val_str("Heap"));
    val_map_set(h, "__data__",        val_list_new());
    val_map_set(h, "push",            val_native(mod_heap_push));
    val_map_set(h, "pop",             val_native(mod_heap_pop));
    val_map_set(h, "peek",            val_native(mod_heap_peek));
    val_map_set(h, "len",             val_native(mod_heap_len));
    return h;
}

/* ── OrderedMap ──────────────────────────────────────────────────── *
 * Backed by a VAL_LIST of [key_str, value] pairs (insertion order).
 * ─────────────────────────────────────────────────────────────── */

static int omap_find(Value* pairs, const char* key) {
    if (!pairs || pairs->type != VAL_LIST) return -1;
    int n = pairs->as.list->length;
    for (int i = 0; i < n; i++) {
        Value* pair = pairs->as.list->items[i];
        if (!pair || pair->type != VAL_LIST || pair->as.list->length < 1) continue;
        Value* k = pair->as.list->items[0];
        if (!k || k->type != VAL_STR) continue;
        if (strcmp(k->as.string, key) == 0) return i;
    }
    return -1;
}

NATIVE(omap_set) {
    /* args[0]=self, args[1]=key, args[2]=value */
    CHECK_ARGC(OrderedMap.set, 3);
    Value* pairs = SELF_DATA("__data__");
    if (!pairs || pairs->type != VAL_LIST) return val_null();
    char* key = val_to_string(args[1]);
    int idx = omap_find(pairs, key);
    if (idx >= 0) {
        Value* pair = pairs->as.list->items[idx];
        val_list_set(pair, 1, args[2]);
    } else {
        Value* pair = val_list_new();
        val_list_append(pair, val_str(key));
        val_list_append(pair, args[2]);
        val_list_append(pairs, pair);
        val_release(pair);
    }
    free(key);
    return val_null();
}

NATIVE(omap_get) {
    /* args[0]=self, args[1]=key */
    CHECK_ARGC(OrderedMap.get, 2);
    Value* pairs = SELF_DATA("__data__");
    char* key = val_to_string(args[1]);
    int idx = omap_find(pairs, key);
    free(key);
    if (idx < 0) return val_null();
    Value* pair = pairs->as.list->items[idx];
    Value* v = pair->as.list->items[1];
    val_retain(v);
    return v;
}

NATIVE(omap_has) {
    /* args[0]=self, args[1]=key */
    CHECK_ARGC(OrderedMap.has, 2);
    Value* pairs = SELF_DATA("__data__");
    char* key = val_to_string(args[1]);
    int found = omap_find(pairs, key) >= 0;
    free(key);
    return val_bool(found);
}

NATIVE(omap_delete) {
    /* args[0]=self, args[1]=key */
    CHECK_ARGC(OrderedMap.delete, 2);
    Value* pairs = SELF_DATA("__data__");
    char* key = val_to_string(args[1]);
    int idx = omap_find(pairs, key);
    free(key);
    if (idx < 0) return val_bool(0);
    Value* removed = val_list_pop_at(pairs, idx);
    val_release(removed);
    return val_bool(1);
}

NATIVE(omap_keys) {
    /* args[0]=self */
    CHECK_ARGC(OrderedMap.keys, 1);
    Value* pairs = SELF_DATA("__data__");
    Value* result = val_list_new();
    if (!pairs || pairs->type != VAL_LIST) return result;
    int n = pairs->as.list->length;
    for (int i = 0; i < n; i++) {
        Value* pair = pairs->as.list->items[i];
        if (!pair || pair->type != VAL_LIST || pair->as.list->length < 1) continue;
        Value* k = pair->as.list->items[0];
        val_retain(k);
        val_list_append(result, k);
        val_release(k);
    }
    return result;
}

NATIVE(omap_values) {
    /* args[0]=self */
    CHECK_ARGC(OrderedMap.values, 1);
    Value* pairs = SELF_DATA("__data__");
    Value* result = val_list_new();
    if (!pairs || pairs->type != VAL_LIST) return result;
    int n = pairs->as.list->length;
    for (int i = 0; i < n; i++) {
        Value* pair = pairs->as.list->items[i];
        if (!pair || pair->type != VAL_LIST || pair->as.list->length < 2) continue;
        Value* v = pair->as.list->items[1];
        val_retain(v);
        val_list_append(result, v);
        val_release(v);
    }
    return result;
}

NATIVE(omap_items) {
    /* args[0]=self */
    CHECK_ARGC(OrderedMap.items, 1);
    Value* pairs = SELF_DATA("__data__");
    Value* result = val_list_new();
    if (!pairs || pairs->type != VAL_LIST) return result;
    int n = pairs->as.list->length;
    for (int i = 0; i < n; i++) {
        Value* pair = pairs->as.list->items[i];
        if (!pair || pair->type != VAL_LIST) continue;
        Value* copy = val_list_new();
        if (pair->as.list->length >= 1) val_list_append(copy, pair->as.list->items[0]);
        if (pair->as.list->length >= 2) val_list_append(copy, pair->as.list->items[1]);
        val_list_append(result, copy);
        val_release(copy);
    }
    return result;
}

NATIVE(omap_len) {
    /* args[0]=self */
    CHECK_ARGC(OrderedMap.len, 1);
    Value* pairs = SELF_DATA("__data__");
    if (!pairs || pairs->type != VAL_LIST) return val_int(0);
    return val_int((int64_t)pairs->as.list->length);
}

NATIVE(collections_OrderedMap) {
    (void)interp; (void)args; (void)argc;
    Value* om = val_map_new();
    val_map_set(om, "__self_inject__", val_bool(1));
    val_map_set(om, "__type__",        val_str("OrderedMap"));
    val_map_set(om, "__data__",        val_list_new());
    val_map_set(om, "set",             val_native(mod_omap_set));
    val_map_set(om, "get",             val_native(mod_omap_get));
    val_map_set(om, "has",             val_native(mod_omap_has));
    val_map_set(om, "delete",          val_native(mod_omap_delete));
    val_map_set(om, "keys",            val_native(mod_omap_keys));
    val_map_set(om, "values",          val_native(mod_omap_values));
    val_map_set(om, "items",           val_native(mod_omap_items));
    val_map_set(om, "len",             val_native(mod_omap_len));
    return om;
}

/* ── Register collections namespace ──────────────────────────────── */

void modules_register_collections_ns(Env* env) {
    env_define(env, "Deque",      val_native(mod_collections_Deque));
    env_define(env, "Counter",    val_native(mod_collections_Counter));
    env_define(env, "Heap",       val_native(mod_collections_Heap));
    env_define(env, "OrderedMap", val_native(mod_collections_OrderedMap));
}

/* =========================================================
 * G.3 — csv module
 *
 * csv.read(path)            → list of maps
 * csv.write(path, rows)     → bool
 * csv.parse(string)         → list of maps
 * ========================================================= */

/* Parse a single CSV line into a VAL_LIST of strings.
 * Handles double-quoted fields and embedded commas. */
static Value* csv_parse_line(const char* line, int len) {
    Value* fields = val_list_new();
    int i = 0;
    while (1) {
        char* field_buf = (char*)malloc((size_t)len + 2);
        if (!field_buf) break;
        int fi = 0;

        if (i < len && line[i] == '"') {
            i++;  /* skip opening " */
            while (i < len) {
                if (line[i] == '"') {
                    if (i + 1 < len && line[i + 1] == '"') {
                        field_buf[fi++] = '"'; i += 2;
                    } else { i++; break; }
                } else {
                    field_buf[fi++] = line[i++];
                }
            }
            if (i < len && line[i] == ',') i++;
        } else {
            while (i < len && line[i] != ',')
                field_buf[fi++] = line[i++];
            if (i < len) i++;
        }
        field_buf[fi] = '\0';
        val_list_append(fields, val_str(field_buf));
        free(field_buf);

        if (i >= len) break;
    }
    /* Edge case: trailing comma → empty final field already handled by loop */
    return fields;
}

/* Split a string into lines (handles \r\n and \n) */
static Value* csv_split_lines(const char* src) {
    Value* lines = val_list_new();
    const char* p = src;
    const char* start = p;
    while (*p) {
        if (*p == '\n') {
            int ll = (int)(p - start);
            if (ll > 0 && start[ll - 1] == '\r') ll--;
            char* line = (char*)malloc((size_t)ll + 1);
            if (line) {
                memcpy(line, start, (size_t)ll);
                line[ll] = '\0';
                val_list_append(lines, val_str_own(line));
            }
            start = p + 1;
        }
        p++;
    }
    if (p > start) {
        int ll = (int)(p - start);
        if (ll > 0 && start[ll - 1] == '\r') ll--;
        if (ll > 0) {
            char* line = (char*)malloc((size_t)ll + 1);
            if (line) {
                memcpy(line, start, (size_t)ll);
                line[ll] = '\0';
                val_list_append(lines, val_str_own(line));
            }
        }
    }
    return lines;
}

/* Core: lines list → list of maps */
static Value* csv_lines_to_maps(Value* lines) {
    Value* result = val_list_new();
    if (!lines || lines->type != VAL_LIST) return result;
    int nlines = lines->as.list->length;
    if (nlines == 0) return result;

    Value* header_line = lines->as.list->items[0];
    if (!header_line || header_line->type != VAL_STR) return result;
    Value* headers = csv_parse_line(header_line->as.string,
                                     (int)strlen(header_line->as.string));
    int ncols = headers->as.list->length;

    for (int row = 1; row < nlines; row++) {
        Value* data_line = lines->as.list->items[row];
        if (!data_line || data_line->type != VAL_STR) continue;
        if (data_line->as.string[0] == '\0') continue;

        Value* fields = csv_parse_line(data_line->as.string,
                                        (int)strlen(data_line->as.string));
        Value* rowmap = val_map_new();
        for (int c = 0; c < ncols; c++) {
            Value* hdr = val_list_get(headers, c);
            Value* fld = val_list_get(fields,  c);
            if (!hdr || hdr->type != VAL_STR) continue;
            val_map_set(rowmap, hdr->as.string,
                        fld ? fld : val_str(""));
        }
        val_list_append(result, rowmap);
        val_release(rowmap);
        val_release(fields);
    }
    val_release(headers);
    return result;
}

NATIVE(csv_parse) {
    CHECK_ARGC(csv.parse, 1);
    if (args[0]->type != VAL_STR) {
        interp_error(interp, 0, "csv.parse: argument must be a string");
        return NULL;
    }
    Value* lines = csv_split_lines(args[0]->as.string);
    Value* result = csv_lines_to_maps(lines);
    val_release(lines);
    return result;
}

NATIVE(csv_read) {
    CHECK_ARGC(csv.read, 1);
    if (args[0]->type != VAL_STR) {
        interp_error(interp, 0, "csv.read: path must be a string");
        return NULL;
    }
    FILE* f = fopen(args[0]->as.string, "r");
    if (!f) {
        interp_error(interp, 0, "csv.read: cannot open '%s'", args[0]->as.string);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); interp_error(interp, 0, "csv.read: out of memory"); return NULL; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    buf[got] = '\0';
    fclose(f);

    Value* lines = csv_split_lines(buf);
    free(buf);
    Value* result = csv_lines_to_maps(lines);
    val_release(lines);
    return result;
}

static void csv_write_field(FILE* f, const char* s) {
    int needs_quote = 0;
    for (const char* p = s; *p; p++) {
        if (*p == ',' || *p == '"' || *p == '\n' || *p == '\r') {
            needs_quote = 1; break;
        }
    }
    if (needs_quote) {
        fputc('"', f);
        for (const char* p = s; *p; p++) {
            if (*p == '"') fputc('"', f);
            fputc(*p, f);
        }
        fputc('"', f);
    } else {
        fputs(s, f);
    }
}

NATIVE(csv_write) {
    CHECK_ARGC(csv.write, 2);
    if (args[0]->type != VAL_STR) {
        interp_error(interp, 0, "csv.write: path must be a string");
        return NULL;
    }
    if (args[1]->type != VAL_LIST) {
        interp_error(interp, 0, "csv.write: second argument must be a list of maps");
        return NULL;
    }
    Value* rows = args[1];
    int nrows = rows->as.list->length;
    if (nrows == 0) {
        FILE* f = fopen(args[0]->as.string, "w");
        if (!f) return val_bool(0);
        fclose(f); return val_bool(1);
    }

    Value* first = rows->as.list->items[0];
    if (!first || first->type != VAL_MAP) {
        interp_error(interp, 0, "csv.write: rows must be maps");
        return NULL;
    }
    Value* header_keys = val_map_keys(first);
    int ncols = header_keys->as.list->length;

    FILE* f = fopen(args[0]->as.string, "w");
    if (!f) {
        val_release(header_keys);
        interp_error(interp, 0, "csv.write: cannot open '%s'", args[0]->as.string);
        return NULL;
    }

    for (int c = 0; c < ncols; c++) {
        if (c > 0) fputc(',', f);
        csv_write_field(f, header_keys->as.list->items[c]->as.string);
    }
    fputc('\n', f);

    for (int r = 0; r < nrows; r++) {
        Value* row = rows->as.list->items[r];
        if (!row || row->type != VAL_MAP) continue;
        for (int c = 0; c < ncols; c++) {
            if (c > 0) fputc(',', f);
            Value* k = header_keys->as.list->items[c];
            Value* v = val_map_get(row, k->as.string);
            char* sv = v ? val_to_string(v) : NULL;
            csv_write_field(f, sv ? sv : "");
            if (sv) free(sv);
        }
        fputc('\n', f);
    }

    fclose(f);
    val_release(header_keys);
    return val_bool(1);
}

/* ── Register csv namespace ───────────────────────────────────────── */

void modules_register_csv_ns(Env* env) {
    env_define(env, "read",   val_native(mod_csv_read));
    env_define(env, "write",  val_native(mod_csv_write));
    env_define(env, "parse",  val_native(mod_csv_parse));
}

/* =========================================================
 * G.4 — test module
 *
 * Global state tracked in g_test_state.
 * The test module also uses __self_inject__ for expect objects so
 * matchers receive the expect-object as args[0].
 * ========================================================= */

typedef struct {
    int  pass_count;
    int  fail_count;
    char current_suite[128];
    char current_case[128];
} TestState;

static TestState g_test_state = {0, 0, "", ""};
static int g_test_atexit_registered = 0;

static void test_print_summary(void) {
    printf("\nTests: %d passed, %d failed\n",
           g_test_state.pass_count, g_test_state.fail_count);
}

static void test_pass(const char* it_name) {
    g_test_state.pass_count++;
    printf("    \xe2\x9c\x93 %s\n", it_name);
}

static void test_fail(const char* it_name, const char* msg) {
    g_test_state.fail_count++;
    printf("    \xe2\x9c\x97 %s\n", it_name);
    printf("      FAIL: %s\n", msg);
}

/* ── Matcher natives (self-inject: args[0]=expect-obj) ───────────── */

NATIVE(expect_to_equal) {
    /* args[0]=expect_obj, args[1]=expected */
    CHECK_ARGC(to_equal, 2);
    Value* actual    = val_map_get(args[0], "__expect_val__");
    Value* expected  = args[1];
    Value* itn       = val_map_get(args[0], "__it_name__");
    const char* name = (itn && itn->type == VAL_STR)
                       ? itn->as.string : g_test_state.current_case;
    if (val_equal(actual, expected)) {
        test_pass(name);
    } else {
        char* as = val_to_string(actual);
        char* es = val_to_string(expected);
        char msg[512];
        snprintf(msg, sizeof(msg), "expected %s, got %s", es, as);
        test_fail(name, msg);
        free(as); free(es);
    }
    return val_null();
}

NATIVE(expect_to_be_true) {
    /* args[0]=expect_obj */
    CHECK_ARGC(to_be_true, 1);
    Value* actual    = val_map_get(args[0], "__expect_val__");
    Value* itn       = val_map_get(args[0], "__it_name__");
    const char* name = (itn && itn->type == VAL_STR)
                       ? itn->as.string : g_test_state.current_case;
    if (actual && val_truthy(actual)) {
        test_pass(name);
    } else {
        char* as = actual ? val_to_string(actual) : (char*)"null";
        char msg[256];
        snprintf(msg, sizeof(msg), "expected truthy, got %s", as);
        test_fail(name, msg);
        if (actual) free(as);
    }
    return val_null();
}

NATIVE(expect_to_be_false) {
    CHECK_ARGC(to_be_false, 1);
    Value* actual    = val_map_get(args[0], "__expect_val__");
    Value* itn       = val_map_get(args[0], "__it_name__");
    const char* name = (itn && itn->type == VAL_STR)
                       ? itn->as.string : g_test_state.current_case;
    if (!actual || !val_truthy(actual)) {
        test_pass(name);
    } else {
        char* as = val_to_string(actual);
        char msg[256];
        snprintf(msg, sizeof(msg), "expected falsy, got %s", as);
        test_fail(name, msg); free(as);
    }
    return val_null();
}

NATIVE(expect_to_be_null) {
    CHECK_ARGC(to_be_null, 1);
    Value* actual    = val_map_get(args[0], "__expect_val__");
    Value* itn       = val_map_get(args[0], "__it_name__");
    const char* name = (itn && itn->type == VAL_STR)
                       ? itn->as.string : g_test_state.current_case;
    if (!actual || actual->type == VAL_NULL) {
        test_pass(name);
    } else {
        char* as = val_to_string(actual);
        char msg[256]; snprintf(msg, sizeof(msg), "expected null, got %s", as);
        test_fail(name, msg); free(as);
    }
    return val_null();
}

NATIVE(expect_to_contain) {
    /* args[0]=expect_obj, args[1]=item */
    CHECK_ARGC(to_contain, 2);
    Value* actual    = val_map_get(args[0], "__expect_val__");
    Value* item      = args[1];
    Value* itn       = val_map_get(args[0], "__it_name__");
    const char* name = (itn && itn->type == VAL_STR)
                       ? itn->as.string : g_test_state.current_case;
    int found = 0;
    if (actual) {
        if (actual->type == VAL_LIST)
            found = val_list_contains(actual, item);
        else if (actual->type == VAL_STR && item->type == VAL_STR)
            found = strstr(actual->as.string, item->as.string) != NULL;
    }
    if (found) {
        test_pass(name);
    } else {
        char* as = actual ? val_to_string(actual) : (char*)"null";
        char* is = val_to_string(item);
        char msg[512]; snprintf(msg, sizeof(msg), "%s does not contain %s", as, is);
        test_fail(name, msg);
        if (actual) free(as); free(is);
    }
    return val_null();
}

NATIVE(expect_to_be_greater_than) {
    /* args[0]=expect_obj, args[1]=n */
    CHECK_ARGC(to_be_greater_than, 2);
    Value* actual    = val_map_get(args[0], "__expect_val__");
    Value* itn       = val_map_get(args[0], "__it_name__");
    const char* name = (itn && itn->type == VAL_STR)
                       ? itn->as.string : g_test_state.current_case;
    double a = actual ? ((actual->type == VAL_INT)   ? (double)actual->as.integer :
                         (actual->type == VAL_FLOAT)  ? actual->as.number : 0.0) : 0.0;
    double b = (args[1]->type == VAL_INT)   ? (double)args[1]->as.integer :
               (args[1]->type == VAL_FLOAT) ? args[1]->as.number : 0.0;
    if (a > b) {
        test_pass(name);
    } else {
        char msg[256]; snprintf(msg, sizeof(msg), "expected %.10g > %.10g", a, b);
        test_fail(name, msg);
    }
    return val_null();
}

/* test.expect(value) → expect-object with __self_inject__ = true */
NATIVE(test_expect) {
    (void)interp;
    if (argc < 1) return val_map_new();
    Value* obj = val_map_new();
    val_map_set(obj, "__self_inject__",        val_bool(1));
    val_map_set(obj, "__expect_val__",          args[0]);
    val_map_set(obj, "__it_name__",             val_str(g_test_state.current_case));
    val_map_set(obj, "to_equal",                val_native(mod_expect_to_equal));
    val_map_set(obj, "to_be_true",              val_native(mod_expect_to_be_true));
    val_map_set(obj, "to_be_false",             val_native(mod_expect_to_be_false));
    val_map_set(obj, "to_be_null",              val_native(mod_expect_to_be_null));
    val_map_set(obj, "to_contain",              val_native(mod_expect_to_contain));
    val_map_set(obj, "to_be_greater_than",      val_native(mod_expect_to_be_greater_than));
    return obj;
}

/* test.it(name, fn) */
NATIVE(test_it) {
    if (argc < 2) {
        interp_error(interp, 0, "test.it(name, fn) requires 2 arguments");
        return NULL;
    }
    char* name = val_to_string(args[0]);
    snprintf(g_test_state.current_case, sizeof(g_test_state.current_case),
             "%.127s", name);
    free(name);

    Value* fn = args[1];
    if (fn->type == VAL_FUNC) {
        /* Save interpreter state so we can isolate errors inside it() */
        Signal saved_sig = interp->signal;
        Value* saved_ret = interp->return_val;
        interp->signal     = SIG_NONE;
        interp->return_val = NULL;

        Value* r = call_func(interp, fn, NULL, 0, 0);
        if (r) val_release(r);

        if (interp->signal == SIG_ERROR) {
            char msg[256];
            snprintf(msg, sizeof(msg), "runtime error: %s", interp->error_msg);
            test_fail(g_test_state.current_case, msg);
            interp->signal    = SIG_NONE;
            interp->error_msg[0] = '\0';
        }
        if (interp->return_val) val_release(interp->return_val);
        interp->signal     = saved_sig;
        interp->return_val = saved_ret;
    } else if (fn->type == VAL_NATIVE) {
        fn->as.native(interp, NULL, 0);
    }
    return val_null();
}

/* test.describe(name, fn) */
NATIVE(test_describe) {
    if (argc < 2) {
        interp_error(interp, 0, "test.describe(name, fn) requires 2 arguments");
        return NULL;
    }
    char* name = val_to_string(args[0]);
    snprintf(g_test_state.current_suite, sizeof(g_test_state.current_suite),
             "%.127s", name);
    free(name);

    printf("  %s\n", g_test_state.current_suite);

    Value* fn = args[1];
    if (fn->type == VAL_FUNC) {
        Value* r = call_func(interp, fn, NULL, 0, 0);
        if (r) val_release(r);
    } else if (fn->type == VAL_NATIVE) {
        fn->as.native(interp, NULL, 0);
    }
    return val_null();
}

NATIVE(test_summary) {
    (void)interp; (void)args; (void)argc;
    printf("\nTests: %d passed, %d failed\n",
           g_test_state.pass_count, g_test_state.fail_count);
    return val_null();
}

NATIVE(test_reset) {
    (void)interp; (void)args; (void)argc;
    g_test_state.pass_count = 0;
    g_test_state.fail_count = 0;
    g_test_state.current_suite[0] = '\0';
    g_test_state.current_case[0]  = '\0';
    return val_null();
}

/* ── Register test namespace ─────────────────────────────────────── */

void modules_register_test_ns(Env* env) {
    env_define(env, "describe", val_native(mod_test_describe));
    env_define(env, "it",       val_native(mod_test_it));
    env_define(env, "expect",   val_native(mod_test_expect));
    env_define(env, "summary",  val_native(mod_test_summary));
    env_define(env, "reset",    val_native(mod_test_reset));
}

void modules_register_test(Env* env) {
    (void)env;
    if (!g_test_atexit_registered) {
        g_test_state.pass_count    = 0;
        g_test_state.fail_count    = 0;
        g_test_state.current_suite[0] = '\0';
        g_test_state.current_case[0]  = '\0';
        atexit(test_print_summary);
        g_test_atexit_registered = 1;
    }
}
