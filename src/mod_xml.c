/* mod_xml.c — streaming XML parser for SPECTRA
 *
 * Pull-based, SAX-style: holds exactly one element subtree in memory at a
 * time.  Designed for 80 GB Wikipedia / Common Crawl dumps.
 *
 * Public API (registered under the "xml" namespace):
 *   xml.open(path)             → xmlstream userdata, or null on error
 *   xml.next(stream, tag)      → element map, or null at EOF
 *   xml.iter_elements(s, tag)  → alias for xml.next
 *   xml.close(stream)          → null  (destructor also closes on GC)
 *   xml.attr(el, name)         → string or null
 *   xml.children(el, tag)      → list; tag="" returns all children
 *   xml.text(el)               → string (el["text"])
 *
 * Element map structure:
 *   { "tag":      str,           -- element name
 *     "attrs":    map<str,str>,  -- attribute key/value pairs
 *     "text":     str,           -- all text nodes concatenated (entities decoded)
 *     "children": list<map> }    -- child element maps (same recursive structure)
 *
 * Memory contract
 * ---------------
 * xml_parse_element() returns rc=1.  val_map_set_own / val_list_append_own
 * are used throughout: they retain the value (+1) then release the caller's
 * reference (-1), transferring ownership to the container in one step.
 */

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

#include "mod_xml.h"
#include "interpreter.h"
#include "value.h"
#include "env.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define NATIVE(name) static Value* mod_##name(Interpreter* interp, Value** args, int argc)
#define CHECK_ARGC(fn, n) \
    do { if (argc < (n)) { \
        interp_error(interp, 0, "%s expects %d arg(s)", #fn, (n)); \
        return NULL; \
    } } while(0)

/* =========================================================
 * XmlStream
 * ========================================================= */

#define XML_RBUF 65536u   /* 64 KB I/O read buffer */

typedef struct {
    FILE*          f;
    unsigned char* buf;
    size_t         buf_len;
    size_t         buf_pos;
    int            pushback;  /* ≥ 0 = pushed-back char, -1 = empty */
    int            eof;
} XmlStream;

static void xs_destroy(void* p) {
    XmlStream* xs = (XmlStream*)p;
    if (!xs) return;
    if (xs->f)   fclose(xs->f);
    if (xs->buf) free(xs->buf);
    free(xs);
}

static XmlStream* xs_open(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    XmlStream* xs = (XmlStream*)calloc(1, sizeof(XmlStream));
    if (!xs) { fclose(f); return NULL; }
    xs->buf = (unsigned char*)malloc(XML_RBUF);
    if (!xs->buf) { free(xs); fclose(f); return NULL; }
    xs->f = f;  xs->pushback = -1;
    return xs;
}

static int xs_fill(XmlStream* xs) {
    if (xs->eof) return 0;
    xs->buf_len = fread(xs->buf, 1, XML_RBUF, xs->f);
    xs->buf_pos = 0;
    if (!xs->buf_len) { xs->eof = 1; return 0; }
    return 1;
}

static int xs_gc(XmlStream* xs) {   /* get char */
    if (xs->pushback >= 0) { int c = xs->pushback; xs->pushback = -1; return c; }
    if (xs->buf_pos >= xs->buf_len && !xs_fill(xs)) return -1;
    return (int)(unsigned char)xs->buf[xs->buf_pos++];
}

static void xs_ug(XmlStream* xs, int c) { xs->pushback = c; }  /* unget */

/* =========================================================
 * DStr — growable NUL-terminated string
 * ========================================================= */

typedef struct { char* data; size_t len; size_t cap; } DStr;

static void ds_init(DStr* d) { d->data = NULL; d->len = 0; d->cap = 0; }

static void ds_push(DStr* d, char c) {
    if (d->len >= d->cap) {
        size_t nc = d->cap ? d->cap * 2 : 256;
        char* p = (char*)realloc(d->data, nc + 1);
        /* OOM: reset to empty — a truncated half-result is worse than "" */
        if (!p) { free(d->data); d->data=NULL; d->len=0; d->cap=0; return; }
        d->data = p; d->cap = nc;
    }
    d->data[d->len++] = c;
    d->data[d->len]   = '\0';
}

static void ds_push_str(DStr* d, const char* s) {
    for (; *s; s++) ds_push(d, *s);
}

static void ds_clear(DStr* d)  { d->len = 0; if (d->data) d->data[0] = '\0'; }
static void ds_free(DStr* d)   { free(d->data); d->data=NULL; d->len=0; d->cap=0; }
static const char* ds_cstr(const DStr* d) { return d->data ? d->data : ""; }

/* Transfer ownership to a SPECTRA string value; resets d to empty. */
static Value* ds_to_val(DStr* d) {
    if (!d->data || !d->len) { ds_free(d); return val_str(""); }
    Value* v = val_str_own(d->data);
    d->data = NULL; d->len = 0; d->cap = 0;
    return v;
}

/* =========================================================
 * Character classes
 * ========================================================= */

static int is_ws(int c)         { return c==' '||c=='\t'||c=='\n'||c=='\r'; }
static int is_name_s(int c)     { return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||c=='_'||c==':'||c>127; }
static int is_name_c(int c)     { return is_name_s(c)||(c>='0'&&c<='9')||c=='-'||c=='.'; }

/* =========================================================
 * Entity decoding  &amp; &lt; &gt; &quot; &apos; &#dec; &#xhex;
 * ========================================================= */

static void decode_entity(const char* e, DStr* out) {
    if (!strcmp(e,"amp"))  { ds_push(out,'&');  return; }
    if (!strcmp(e,"lt"))   { ds_push(out,'<');  return; }
    if (!strcmp(e,"gt"))   { ds_push(out,'>');  return; }
    if (!strcmp(e,"quot")) { ds_push(out,'"');  return; }
    if (!strcmp(e,"apos")) { ds_push(out,'\''); return; }
    if (e[0]=='#') {
        unsigned long cp = (e[1]=='x'||e[1]=='X') ? strtoul(e+2,NULL,16)
                                                   : strtoul(e+1,NULL,10);
        if      (cp<0x80)     ds_push(out,(char)cp);
        else if (cp<0x800)  { ds_push(out,(char)(0xC0|(cp>>6)));
                               ds_push(out,(char)(0x80|(cp&0x3F))); }
        else if (cp<0x10000){ ds_push(out,(char)(0xE0|(cp>>12)));
                               ds_push(out,(char)(0x80|((cp>>6)&0x3F)));
                               ds_push(out,(char)(0x80|(cp&0x3F))); }
        else                { ds_push(out,(char)(0xF0|(cp>>18)));
                               ds_push(out,(char)(0x80|((cp>>12)&0x3F)));
                               ds_push(out,(char)(0x80|((cp>>6)&0x3F)));
                               ds_push(out,(char)(0x80|(cp&0x3F))); }
        return;
    }
    ds_push(out,'&'); ds_push_str(out,e); ds_push(out,';');
}

/* Read &entity; from stream (& already consumed), decode into out. */
static void xs_entity(XmlStream* xs, DStr* scratch, DStr* out) {
    ds_clear(scratch);
    int c;
    while ((c=xs_gc(xs))>=0 && c!=';' && scratch->len<64) ds_push(scratch,(char)c);
    decode_entity(ds_cstr(scratch), out);
}

/* =========================================================
 * Skippers
 * ========================================================= */

static void xs_skip_comment(XmlStream* xs) {    /* <!-- already consumed */
    int d=0,c;
    while ((c=xs_gc(xs))>=0) { if(c=='-') d++; else if(c=='>'&&d>=2) return; else d=0; }
}

static void xs_cdata_to(XmlStream* xs, DStr* out) { /* <![CDATA[ already consumed */
    int b=0,c;
    while ((c=xs_gc(xs))>=0) {
        if (c==']') b++;
        else if (c=='>'&&b>=2) return;
        else { for(int i=0;i<b;i++) ds_push(out,']'); b=0; ds_push(out,(char)c); }
    }
}

static void xs_skip_pi(XmlStream* xs) {         /* <? already consumed */
    int p=0,c;
    while ((c=xs_gc(xs))>=0) { if(c=='>'&&p=='?') return; p=c; }
}

static void xs_skip_gt(XmlStream* xs) {
    int c; while ((c=xs_gc(xs))>=0 && c!='>');
}

/* =========================================================
 * xs_scan_to_tag
 *
 * Scans forward until <tagname followed by ws / '>' / '/'.
 * Skips comments, CDATA, PIs, and closing tags in-flight so we
 * never false-match on content that happens to look like our tag.
 *
 * Returns 1 (found): stream is positioned at the boundary char
 *   after the tag name (ungotten), ready for attribute parsing.
 * Returns 0: EOF.
 * ========================================================= */

static int xs_scan_to_tag(XmlStream* xs, const char* tag) {
    size_t tlen = strlen(tag);
    DStr n; ds_init(&n);
    int c;

    while ((c=xs_gc(xs))>=0) {
        if (c!='<') continue;
        int c2=xs_gc(xs); if (c2<0) break;

        if (c2=='!') {
            int c3=xs_gc(xs);
            if (c3=='-') { int c4=xs_gc(xs); if(c4=='-') xs_skip_comment(xs); }
            else if (c3=='[') {
                char ck[6]={0}; int ok=1;
                for (int i=0;i<6;i++) { int x=xs_gc(xs); if(x<0){ok=0;break;} ck[i]=(char)x; }
                if (ok && !memcmp(ck,"CDATA[",6)) { /* skip to ]]> without storing */
                    int b=0,x;
                    while((x=xs_gc(xs))>=0){if(x==']')b++;else if(x=='>'&&b>=2)break;else b=0;}
                } else xs_skip_gt(xs);
            } else xs_skip_gt(xs);
            continue;
        }
        if (c2=='?') { xs_skip_pi(xs); continue; }
        if (c2=='/') { xs_skip_gt(xs); continue; }
        if (!is_name_s(c2)) continue;

        /* Read the tag name */
        ds_clear(&n);
        ds_push(&n,(char)c2);
        int bnd;
        while ((bnd=xs_gc(xs))>=0 && is_name_c(bnd)) ds_push(&n,(char)bnd);

        if (n.len==tlen && !memcmp(ds_cstr(&n),tag,tlen) &&
            (bnd<0||is_ws(bnd)||bnd=='>'||bnd=='/')) {
            if (bnd>=0) xs_ug(xs,bnd);
            ds_free(&n);
            return 1;
        }
        if (bnd>=0) xs_ug(xs,bnd);
    }
    ds_free(&n);
    return 0;
}

/* =========================================================
 * xml_parse_element (recursive)
 *
 * Called after <tagname has been consumed and the boundary char
 * (space / '>' / '/') has been ungotten into the stream.
 *
 * Returns an owned map (rc=1):
 *   { tag, attrs, text, children }
 * ========================================================= */

static Value* xml_parse_element(XmlStream* xs, const char* tag,
                                 Interpreter* interp) {
    Value* el       = val_map_new();
    Value* attrs    = val_map_new();
    Value* children = val_list_new();
    DStr text;  ds_init(&text);
    DStr aname; ds_init(&aname);  /* attribute name */
    DStr aval;  ds_init(&aval);   /* attribute value */
    DStr ent;   ds_init(&ent);    /* entity name scratch */

    val_map_set_own(el, "tag", val_str(tag));

    /* ── Attributes ─────────────────────────────────────────────── */
    int self_closing = 0;
    {
        int c;
        for (;;) {
            while ((c=xs_gc(xs))>=0 && is_ws(c));   /* skip whitespace */
            if (c<0||c=='>') break;
            if (c=='/') {
                int nx=xs_gc(xs);
                if (nx=='>') { self_closing=1; break; }
                if (nx>=0) xs_ug(xs,nx);
                break;
            }
            if (!is_name_s(c)) { xs_ug(xs,c); break; }

            /* attr name */
            ds_clear(&aname);
            ds_push(&aname,(char)c);
            while ((c=xs_gc(xs))>=0 && is_name_c(c)) ds_push(&aname,(char)c);

            /* skip ws, expect '=' */
            while (c>=0 && is_ws(c)) c=xs_gc(xs);
            if (c=='=') {
                while ((c=xs_gc(xs))>=0 && is_ws(c));
                if (c=='"'||c=='\'') {
                    int q=c;
                    ds_clear(&aval);
                    while ((c=xs_gc(xs))>=0 && c!=q) {
                        if (c=='&') xs_entity(xs,&ent,&aval);
                        else        ds_push(&aval,(char)c);
                    }
                    val_map_set_own(attrs, ds_cstr(&aname), val_str(ds_cstr(&aval)));
                } else {
                    val_map_set_own(attrs, ds_cstr(&aname), val_str(""));
                    if (c>=0) xs_ug(xs,c);
                }
            } else {
                val_map_set_own(attrs, ds_cstr(&aname), val_str(""));
                if (c>=0) xs_ug(xs,c);
            }
        }
    }

    val_map_set_own(el, "attrs", attrs);

    if (self_closing) {
        val_map_set_own(el, "text",     val_str(""));
        val_map_set_own(el, "children", children);
        ds_free(&text); ds_free(&aname); ds_free(&aval); ds_free(&ent);
        return el;
    }

    /* ── Content ────────────────────────────────────────────────── */
    {
        int c;
        while ((c=xs_gc(xs))>=0) {
            if (c!='<') {
                if (c=='&') xs_entity(xs,&ent,&text);
                else        ds_push(&text,(char)c);
                continue;
            }

            int c2=xs_gc(xs); if (c2<0) break;

            if (c2=='!') {
                int c3=xs_gc(xs);
                if (c3=='-') { int c4=xs_gc(xs); if(c4=='-') xs_skip_comment(xs); }
                else if (c3=='[') {
                    char ck[6]={0}; int ok=1;
                    for (int i=0;i<6;i++){int x=xs_gc(xs);if(x<0){ok=0;break;}ck[i]=(char)x;}
                    if (ok && !memcmp(ck,"CDATA[",6)) xs_cdata_to(xs,&text);
                    else xs_skip_gt(xs);
                } else xs_skip_gt(xs);
                continue;
            }

            if (c2=='?') { xs_skip_pi(xs); continue; }

            if (c2=='/') {
                /* closing tag: consume name + '>' */
                while ((c=xs_gc(xs))>=0 && is_name_c(c));
                while (c>=0 && c!='>') c=xs_gc(xs);
                break;
            }

            /* child element */
            if (!is_name_s(c2)) continue;
            ds_clear(&aname);
            ds_push(&aname,(char)c2);
            int bnd;
            while ((bnd=xs_gc(xs))>=0 && is_name_c(bnd)) ds_push(&aname,(char)bnd);
            if (bnd>=0) xs_ug(xs,bnd);

            /* snapshot tag name before recursive call clobbers aname */
            char ctag[256];
            size_t clen = aname.len;
            memcpy(ctag, ds_cstr(&aname), clen);
            ctag[clen] = '\0';

            Value* child = xml_parse_element(xs, ctag, interp);
            if (child) val_list_append_own(children, child);
        }
    }

    val_map_set_own(el, "text",     ds_to_val(&text));
    val_map_set_own(el, "children", children);

    ds_free(&aname); ds_free(&aval); ds_free(&ent);
    /* text was consumed by ds_to_val */
    return el;
}

/* =========================================================
 * Type accessor
 * ========================================================= */

static XmlStream* as_xs(Value* v) {
    if (!v || v->type!=VAL_USERDATA) return NULL;
    if (strcmp(v->as.userdata.tag,"xmlstream")!=0) return NULL;
    return (XmlStream*)v->as.userdata.ptr;
}

/* =========================================================
 * SPECTRA natives
 * ========================================================= */

NATIVE(xml_open) {
    CHECK_ARGC(xml.open, 1);
    if (args[0]->type!=VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "xml.open: path must be a string"); return NULL;
    }
    XmlStream* xs = xs_open(args[0]->as.string);
    if (!xs) return val_null();
    return val_userdata(xs, "xmlstream", xs_destroy);
}

NATIVE(xml_next) {
    CHECK_ARGC(xml.next, 2);
    XmlStream* xs = as_xs(args[0]);
    if (!xs) {
        interp_error(interp, 0, "xml.next: first arg must be an xmlstream"); return NULL;
    }
    if (args[1]->type!=VAL_STR || !args[1]->as.string) {
        interp_error(interp, 0, "xml.next: second arg must be a tag-name string"); return NULL;
    }
    if (!xs_scan_to_tag(xs, args[1]->as.string)) return val_null();
    return xml_parse_element(xs, args[1]->as.string, interp);
}

NATIVE(xml_close) {
    CHECK_ARGC(xml.close, 1);
    XmlStream* xs = as_xs(args[0]);
    if (xs && xs->f) { fclose(xs->f); xs->f = NULL; }
    return val_null();
}

NATIVE(xml_attr) {
    CHECK_ARGC(xml.attr, 2);
    if (args[0]->type!=VAL_MAP) {
        interp_error(interp, 0, "xml.attr: first arg must be an element map"); return NULL;
    }
    if (args[1]->type!=VAL_STR || !args[1]->as.string) {
        interp_error(interp, 0, "xml.attr: second arg must be a string"); return NULL;
    }
    Value* a = val_map_get(args[0], "attrs");
    if (!a || a->type!=VAL_MAP) return val_null();
    Value* v = val_map_get(a, args[1]->as.string);
    return v ? val_retain(v) : val_null();
}

NATIVE(xml_children) {
    CHECK_ARGC(xml.children, 2);
    if (args[0]->type!=VAL_MAP) {
        interp_error(interp, 0, "xml.children: first arg must be an element map"); return NULL;
    }
    if (args[1]->type!=VAL_STR) {
        interp_error(interp, 0, "xml.children: second arg must be a tag string"); return NULL;
    }
    Value* ch = val_map_get(args[0], "children");
    if (!ch || ch->type!=VAL_LIST) return val_list_new();

    const char* filter = args[1]->as.string;
    int all = (!filter || !filter[0]);
    Value* out = val_list_new();
    SpectList* lst = ch->as.list;
    for (int i = 0; i < lst->length; i++) {
        Value* item = lst->items[i];
        if (!item || item->type!=VAL_MAP) continue;
        if (all) { val_list_append(out, item); continue; }
        Value* t = val_map_get(item, "tag");
        if (t && t->type==VAL_STR && t->as.string &&
            !strcmp(t->as.string, filter))
            val_list_append(out, item);
    }
    return out;
}

NATIVE(xml_text) {
    CHECK_ARGC(xml.text, 1);
    if (args[0]->type!=VAL_MAP) {
        interp_error(interp, 0, "xml.text: arg must be an element map"); return NULL;
    }
    Value* t = val_map_get(args[0], "text");
    return t ? val_retain(t) : val_str("");
}

/* =========================================================
 * Registration
 * ========================================================= */

/* val_native() returns rc=1; env_define retains (+1); caller must release. */
#define REG(name, fn) do { Value* _v = val_native(fn); env_define(env, name, _v); val_release(_v); } while(0)

void modules_register_xml_ns(Env* env) {
    REG("open",          mod_xml_open);
    REG("next",          mod_xml_next);
    REG("iter_elements", mod_xml_next);   /* alias — same fn, separate Value */
    REG("close",         mod_xml_close);
    REG("attr",          mod_xml_attr);
    REG("children",      mod_xml_children);
    REG("text",          mod_xml_text);
}
#undef REG
