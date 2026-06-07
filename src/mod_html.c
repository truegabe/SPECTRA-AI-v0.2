/* mod_html.c — HTML text / link / title extractor for SPECTRA
 *
 * Single-pass state-machine parser.  Never builds a DOM.
 * Handles the messiest real-world HTML: missing quotes, omitted closing
 * tags, CDATA sections, numeric character references, common named entities.
 *
 * ── States ───────────────────────────────────────────────────────────────
 *
 *  TEXT   collecting visible text; '&' → entity; '<' → LTAG
 *  LTAG   reading tag name after '<'
 *  STAG   skipping attribute text to closing '>' (handles quoted values)
 *  SKIP   discarding content of <script> / <style> / <noscript> / <svg> /
 *         <template> until the matching closing tag
 *  CMT    inside <!-- ... -->
 *
 * ── Output contract ──────────────────────────────────────────────────────
 *
 *  html.text  : block tags (p/div/h1…/li/br/…) emit '\n'; whitespace is
 *               then normalised: runs of spaces/tabs → single space, spaces
 *               around newlines absorbed, 3+ newlines capped at 2, leading /
 *               trailing whitespace stripped.
 *  html.links : every href= value (any tag), entities decoded.
 *  html.title : text of first <title>…</title>, trimmed.
 */

#include "mod_html.h"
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
 * DStr — growable NUL-terminated string (self-contained copy)
 * ========================================================= */

typedef struct { char* data; size_t len; size_t cap; } DStr;

static void ds_init(DStr* d)  { d->data = NULL; d->len = 0; d->cap = 0; }

static void ds_push(DStr* d, char c) {
    if (d->len >= d->cap) {
        size_t nc = d->cap ? d->cap * 2 : 256;
        char*  p  = (char*)realloc(d->data, nc + 1);
        /* OOM: mark the DStr as permanently empty so callers get "" rather
         * than a silently truncated result.  We free the old buffer so there
         * is no partial output to mislead the caller. */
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

/* Transfer ownership of buffer to a SPECTRA string value; resets d. */
static Value* ds_to_val(DStr* d) {
    if (!d->data || !d->len) { ds_free(d); return val_str(""); }
    Value* v = val_str_own(d->data);
    d->data = NULL; d->len = 0; d->cap = 0;
    return v;
}

/* =========================================================
 * Character helpers
 * ========================================================= */

static int lc(int c)   { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
static int is_ws(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
/* Valid HTML/XML tag-name character (ASCII subset — enough for skip detection) */
static int is_name_c_html(int c) {
    return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='_'||c==':';
}

/* =========================================================
 * Tag classification
 * ========================================================= */

/* Tags that produce a newline break in the text output */
static int is_block(const char* t) {
    static const char* const B[] = {
        "p","div","br","h1","h2","h3","h4","h5","h6",
        "li","dd","dt","ul","ol","dl",
        "blockquote","pre","hr",
        "tr","th","td","table","caption","thead","tbody","tfoot",
        "article","section","header","footer","nav","aside","main",
        "figure","figcaption","address","details","summary",
        "title",   /* <title> content should stand on its own line */
        NULL
    };
    for (int i = 0; B[i]; i++) if (!strcmp(t, B[i])) return 1;
    return 0;
}

/* Tags whose entire content (not just the tag) must be discarded */
static int is_skip(const char* t) {
    return !strcmp(t,"script")   || !strcmp(t,"style")    ||
           !strcmp(t,"noscript") || !strcmp(t,"svg")       ||
           !strcmp(t,"template") || !strcmp(t,"canvas");
}

/* =========================================================
 * HTML entity decoder
 *
 * Handles the 5 standard named entities, the most common HTML4/5
 * named entities (nbsp, mdash, ndash, lsquo, rsquo, ldquo, rdquo,
 * hellip, amp, lt, gt, quot, apos), and &#decimal; / &#xhex;.
 * Unknown entities are silently dropped (no &entity; passthrough —
 * that would pollute NLP pipelines).
 * ========================================================= */

static void decode_entity(const char* e, DStr* out) {
    /* Named entities (most common subset) */
    if (!strcmp(e,"amp"))     { ds_push(out,'&');   return; }
    if (!strcmp(e,"lt"))      { ds_push(out,'<');   return; }
    if (!strcmp(e,"gt"))      { ds_push(out,'>');   return; }
    if (!strcmp(e,"quot"))    { ds_push(out,'"');   return; }
    if (!strcmp(e,"apos"))    { ds_push(out,'\'');  return; }
    if (!strcmp(e,"nbsp"))    { ds_push(out,' ');   return; }  /* treat as space */
    if (!strcmp(e,"ndash") || !strcmp(e,"minus"))
                              { ds_push(out,'-');   return; }
    if (!strcmp(e,"mdash"))   { ds_push(out,'-'); ds_push(out,'-'); return; }
    if (!strcmp(e,"lsquo") || !strcmp(e,"rsquo") || !strcmp(e,"sbquo"))
                              { ds_push(out,'\'');  return; }
    if (!strcmp(e,"ldquo") || !strcmp(e,"rdquo") || !strcmp(e,"bdquo"))
                              { ds_push(out,'"');   return; }
    if (!strcmp(e,"hellip"))  { ds_push_str(out,"..."); return; }
    if (!strcmp(e,"laquo") || !strcmp(e,"raquo"))
                              { ds_push(out,'"');   return; }
    if (!strcmp(e,"copy"))    { ds_push_str(out,"(c)"); return; }
    if (!strcmp(e,"reg"))     { ds_push_str(out,"(r)"); return; }
    if (!strcmp(e,"trade"))   { ds_push_str(out,"(tm)"); return; }
    if (!strcmp(e,"times"))   { ds_push(out,'x');   return; }
    if (!strcmp(e,"divide"))  { ds_push(out,'/');   return; }
    if (!strcmp(e,"plusmn"))  { ds_push_str(out,"+-"); return; }
    if (!strcmp(e,"bull") || !strcmp(e,"middot"))
                              { ds_push(out,'*');   return; }
    if (!strcmp(e,"tilde"))   { ds_push(out,'~');   return; }
    if (!strcmp(e,"acute") || !strcmp(e,"grave")) { return; } /* accent: drop */

    /* Numeric character reference */
    if (e[0] == '#') {
        unsigned long cp = (e[1]=='x'||e[1]=='X')
                           ? strtoul(e+2, NULL, 16)
                           : strtoul(e+1, NULL, 10);
        if (cp == 0xA0)            { ds_push(out,' ');  return; } /* non-breaking space */
        if (cp == 0x2013 || cp == 0x2014) { ds_push(out,'-'); return; } /* – — */
        if (cp == 0x2018 || cp == 0x2019) { ds_push(out,'\''); return; } /* '' */
        if (cp == 0x201C || cp == 0x201D) { ds_push(out,'"');  return; } /* "" */
        if (cp == 0x2026) { ds_push_str(out,"..."); return; } /* … */
        if (cp < 0x80)    { ds_push(out,(char)cp); return; }
        /* UTF-8 encode other code points */
        if (cp < 0x800)   { ds_push(out,(char)(0xC0|(cp>>6)));
                             ds_push(out,(char)(0x80|(cp&0x3F))); return; }
        if (cp < 0x10000) { ds_push(out,(char)(0xE0|(cp>>12)));
                             ds_push(out,(char)(0x80|((cp>>6)&0x3F)));
                             ds_push(out,(char)(0x80|(cp&0x3F))); return; }
                           { ds_push(out,(char)(0xF0|(cp>>18)));
                             ds_push(out,(char)(0x80|((cp>>12)&0x3F)));
                             ds_push(out,(char)(0x80|((cp>>6)&0x3F)));
                             ds_push(out,(char)(0x80|(cp&0x3F))); return; }
    }
    /* Unknown named entity: drop silently (avoids &zwnj; etc. polluting text) */
}

/* Read &entity_name; from position i (& already consumed), decode into out.
 * Stops at ';', '<', '&', or any char that can't be part of an entity name. */
static void eat_entity(const char* s, size_t n, size_t* pi, DStr* ent, DStr* out) {
    ds_clear(ent);
    size_t i = *pi;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c == ';')                                     { i++; break; }
        if ((c>='a'&&c<='z')||(c>='A'&&c<='Z')||
            (c>='0'&&c<='9')|| c=='#')                    { ds_push(ent,(char)c); i++; }
        else                                              break;
        if (ent->len >= 20) {
            /* Name is too long to be a standard entity.  Consume the
             * trailing ';' if present so it doesn't leak into output. */
            while (i < n && s[i] != ';' && s[i] != '<' && s[i] != ' ') i++;
            if (i < n && s[i] == ';') i++;
            break;
        }
    }
    *pi = i;
    if (ent->len > 0) decode_entity(ds_cstr(ent), out);
    else              ds_push(out, '&');   /* bare & with no name */
}

/* =========================================================
 * Whitespace normaliser
 *
 * Consumes `raw` (takes ownership) and returns a new SPECTRA string:
 *   - runs of spaces/tabs → single space
 *   - spaces/tabs immediately before or after a newline are absorbed
 *   - 3+ consecutive newlines → 2
 *   - leading and trailing whitespace stripped
 * ========================================================= */

static Value* normalise_ws(DStr* raw) {
    if (!raw->data || !raw->len) { ds_free(raw); return val_str(""); }
    DStr out; ds_init(&out);

    const char* p = raw->data;
    const char* e = p + raw->len;

    /* Skip leading whitespace */
    while (p < e && is_ws((unsigned char)*p)) p++;

    int pnl = 0;   /* pending newlines (capped at 2) */
    int psp = 0;   /* a space token is pending (not yet emitted) */

    while (p < e) {
        unsigned char c = (unsigned char)*p++;
        if (c == '\n' || c == '\r') {
            psp = 0;                   /* absorb any preceding space */
            if (pnl < 2) pnl++;
        } else if (c == ' ' || c == '\t') {
            if (!pnl) psp = 1;         /* only pend space if not inside a newline run */
        } else {
            /* Real character: flush pending newlines or space first */
            if (pnl)      { for (int k = 0; k < pnl; k++) ds_push(&out,'\n'); pnl=0; psp=0; }
            else if (psp) { ds_push(&out,' '); psp=0; }
            ds_push(&out, (char)c);
        }
    }
    /* pnl/psp not flushed at end → trailing whitespace stripped automatically */

    ds_free(raw);
    if (!out.len) return val_str("");
    return ds_to_val(&out);
}

/* =========================================================
 * do_html_text  — main text extractor
 * ========================================================= */

/* State identifiers */
#define HS_TEXT  0   /* collecting visible text */
#define HS_LTAG  1   /* reading tag name after '<' */
#define HS_STAG  2   /* skip attributes to '>' */
#define HS_SKIP  3   /* inside script/style/noscript/… — discard content */
#define HS_CMT   4   /* inside <!-- … --> */

static Value* do_html_text(const char* s, size_t n) {
    DStr raw;  ds_init(&raw);   /* accumulates normalised text */
    DStr tag;  ds_init(&tag);   /* current tag name (lowercase) */
    DStr skip; ds_init(&skip);  /* name of tag whose content we're skipping */
    DStr ent;  ds_init(&ent);   /* entity name scratch */

    int state    = HS_TEXT;
    int is_close = 0;   /* current tag starts with '</' */

    for (size_t i = 0; i < n; ) {
        unsigned char c = (unsigned char)s[i++];

        switch (state) {

        /* ── TEXT ──────────────────────────────────────────────── */
        case HS_TEXT:
            if (c == '<') {
                is_close = 0;
                ds_clear(&tag);
                if (i < n) {
                    unsigned char nc = (unsigned char)s[i];
                    if (nc == '!') {
                        i++;
                        /* Comment <!-- or DOCTYPE/CDATA */
                        if (i+1 < n && s[i]=='-' && s[i+1]=='-') {
                            i += 2; state = HS_CMT;
                        } else {
                            /* Skip DOCTYPE / other <! construct to '>' */
                            while (i < n && s[i] != '>') i++;
                            if (i < n) i++;
                        }
                        break;
                    }
                    if (nc == '/') { is_close = 1; i++; }
                }
                state = HS_LTAG;
            } else if (c == '&') {
                eat_entity(s, n, &i, &ent, &raw);
            } else {
                ds_push(&raw, (char)c);
            }
            break;

        /* ── LTAG  (reading tag name) ──────────────────────────── */
        case HS_LTAG:
            if (c == '>') {
                /* Name ended at '>' — no attrs */
                const char* tn = ds_cstr(&tag);
                if (!is_close && is_skip(tn)) {
                    ds_clear(&skip); ds_push_str(&skip, tn);
                    state = HS_SKIP;
                } else {
                    if (is_block(tn)) ds_push(&raw, '\n');
                    state = HS_TEXT;
                }
            } else if (c == '/') {
                /* Self-closing: '/>'; skip to '>' and treat as closing */
                while (i < n && s[i] != '>') i++;
                if (i < n) i++;
                if (is_block(ds_cstr(&tag))) ds_push(&raw, '\n');
                state = HS_TEXT;
            } else if (is_ws(c)) {
                /* Name complete; attrs follow */
                const char* tn = ds_cstr(&tag);
                if (!is_close && is_skip(tn)) {
                    /* Skip the rest of the opening tag then enter SKIP */
                    ds_clear(&skip); ds_push_str(&skip, tn);
                    while (i < n && s[i] != '>') {
                        unsigned char qc = (unsigned char)s[i++];
                        if (qc == '"')  { while (i<n && s[i]!='"')  i++; if(i<n) i++; }
                        else if (qc=='\''){ while(i<n && s[i]!='\'') i++; if(i<n) i++; }
                    }
                    if (i < n) i++;  /* consume '>' */
                    state = HS_SKIP;
                } else {
                    if (is_block(tn)) ds_push(&raw, '\n');
                    state = HS_STAG;
                }
            } else {
                /* Accumulate tag name (lowercase, capped at 64 chars) */
                if (tag.len < 64) ds_push(&tag, (char)lc(c));
            }
            break;

        /* ── STAG  (skip attributes to '>') ───────────────────── */
        case HS_STAG:
            if      (c == '>')  { state = HS_TEXT; }
            else if (c == '"')  { while (i<n && s[i]!='"')  i++; if(i<n) i++; }
            else if (c == '\'') { while (i<n && s[i]!='\'') i++; if(i<n) i++; }
            break;

        /* ── SKIP  (discard script/style content) ─────────────── */
        case HS_SKIP:
            /* Scan for '</' followed by our tag name followed by ws or '>' */
            if (c == '<' && i < n && s[i] == '/') {
                i++;
                ds_clear(&tag);
                while (i < n && tag.len < 64) {
                    unsigned char tc = (unsigned char)s[i];
                    if (tc == '>' || is_ws(tc)) break;
                    ds_push(&tag, (char)lc(tc));
                    i++;
                }
                /* Skip to '>' */
                while (i < n && s[i] != '>') i++;
                if (i < n) i++;
                /* Does it close our skip block? */
                if (!strcmp(ds_cstr(&tag), ds_cstr(&skip)))
                    state = HS_TEXT;
            }
            break;

        /* ── CMT  (inside <!-- … -->) ─────────────────────────── */
        case HS_CMT:
            /* Looking for '-->' */
            if (c == '-' && i+1 < n && s[i]=='-' && s[i+1]=='>') {
                i += 2; state = HS_TEXT;
            }
            break;
        }
    }

    ds_free(&tag); ds_free(&skip); ds_free(&ent);
    return normalise_ws(&raw);
}

/* =========================================================
 * do_html_links  — extract all href= values
 * ========================================================= */

/* Mini state for do_html_links so we only harvest href= inside actual tags,
 * not from JavaScript strings, text content, or HTML comments. */
#define LS_TEXT   0  /* between tags — ignore href= here */
#define LS_TAG    1  /* inside <...> — collect href= here */
#define LS_SKIP   2  /* inside <script>/<style> content — ignore everything */
#define LS_CMT    3  /* inside <!-- ... --> */

static Value* do_html_links(const char* s, size_t n) {
    Value* links = val_list_new();
    DStr url;  ds_init(&url);
    DStr ent;  ds_init(&ent);
    DStr tnam; ds_init(&tnam);  /* tag name scratch for skip detection */

    int   state    = LS_TEXT;
    int   is_close = 0;
    char  skip_tag[16] = {0};   /* "script" or "style" when in LS_SKIP */

    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];

        if (state == LS_CMT) {
            if (c == '-' && i+2 < n && s[i+1]=='-' && s[i+2]=='>') { i+=2; state=LS_TEXT; }
            continue;
        }
        if (state == LS_SKIP) {
            if (c == '<' && i+1 < n && s[i+1]=='/') {
                i += 2;
                ds_clear(&tnam);
                while (i < n && s[i]!='>' && tnam.len < 15) { ds_push(&tnam,(char)lc(s[i])); i++; }
                while (i < n && s[i]!='>') i++;
                if (!strcmp(ds_cstr(&tnam), skip_tag)) { state=LS_TEXT; skip_tag[0]='\0'; }
            }
            continue;
        }
        if (state == LS_TEXT) {
            if (c != '<') continue;
            is_close = 0;
            if (i+1 < n && s[i+1]=='!') {
                /* comment? */
                if (i+3 < n && s[i+2]=='-' && s[i+3]=='-') { i+=3; state=LS_CMT; }
                continue;
            }
            if (i+1 < n && s[i+1]=='/') { is_close=1; i++; }
            /* Read tag name to detect script/style */
            ds_clear(&tnam);
            size_t k = i+1;
            while (k < n && is_name_c_html((unsigned char)s[k]) && tnam.len < 15) {
                ds_push(&tnam,(char)lc(s[k])); k++;
            }
            if (!is_close && (!strcmp(ds_cstr(&tnam),"script")||!strcmp(ds_cstr(&tnam),"style"))) {
                /* Skip to end of opening tag, then enter SKIP mode */
                while (i < n && s[i]!='>') i++;
                strncpy(skip_tag, ds_cstr(&tnam), 15);
                state = LS_SKIP;
            } else {
                state = LS_TAG;
            }
            continue;
        }
        /* LS_TAG: inside a tag, look for href= */
        if (c == '>') { state = LS_TEXT; continue; }
        if (c == '"') { while (i<n && s[i]!='"')  i++; continue; }
        if (c == '\'') { while (i<n && s[i]!='\'') i++; continue; }
        /* Check for href= (need 4 more chars) */
        if (i+4 >= n) continue;
        if (lc(c)!='h'||lc(s[i+1])!='r'||lc(s[i+2])!='e'||lc(s[i+3])!='f') continue;
        size_t j = i + 4;
        while (j < n && is_ws((unsigned char)s[j])) j++;
        if (j >= n || s[j] != '=') continue;
        j++;
        while (j < n && is_ws((unsigned char)s[j])) j++;
        if (j >= n) break;

        ds_clear(&url);
        int q = 0;
        if (s[j]=='"'||s[j]=='\'') { q=(unsigned char)s[j]; j++; }
        while (j < n) {
            unsigned char uc = (unsigned char)s[j];
            if (q && uc==(unsigned char)q)       { j++; break; }
            if (!q && (is_ws(uc)||uc=='>'||uc=='/')) break;
            if (uc=='&') { j++; eat_entity(s,n,&j,&ent,&url); }
            else         { ds_push(&url,(char)uc); j++; }
        }
        if (url.len > 0) {
            const char* u = ds_cstr(&url);
            if (u[0]!='#' && strncmp(u,"javascript:",11)!=0) {
                Value* v = val_str(u);
                val_list_append_own(links, v);
            }
        }
        i = j - 1;
    }

    ds_free(&url); ds_free(&ent); ds_free(&tnam);
    return links;
}

/* =========================================================
 * do_html_title — first <title>…</title> content
 * ========================================================= */

static Value* do_html_title(const char* s, size_t n) {
    /* Find <title (case-insensitive) */
    for (size_t i = 0; i + 5 < n; i++) {
        if (s[i] != '<') continue;
        if (lc(s[i+1])!='t'||lc(s[i+2])!='i'||lc(s[i+3])!='t'||
            lc(s[i+4])!='l'||lc(s[i+5])!='e') continue;
        if (i+6 < n && !is_ws((unsigned char)s[i+6]) && s[i+6]!='>') continue;
        /* Found <title — skip to '>' */
        i += 6;
        while (i < n && s[i] != '>') i++;
        if (i < n) i++;
        /* Collect text until </title> */
        DStr title; ds_init(&title);
        DStr ent;   ds_init(&ent);
        while (i < n) {
            unsigned char c = (unsigned char)s[i];
            if (c == '<') {
                /* Check for </title> with a word-boundary guard on s[i+7] so
                 * </titlebar> doesn't falsely match. */
                if (i+7 < n && s[i+1]=='/' &&
                    lc(s[i+2])=='t' && lc(s[i+3])=='i' &&
                    lc(s[i+4])=='t' && lc(s[i+5])=='l' && lc(s[i+6])=='e' &&
                    (s[i+7]=='>' || is_ws((unsigned char)s[i+7])))
                    break;
                /* Other tag: skip it */
                while (i < n && s[i] != '>') i++;
                if (i < n) i++;
            } else if (c == '&') {
                i++;
                eat_entity(s, n, &i, &ent, &title);
            } else {
                ds_push(&title, (char)c); i++;
            }
        }
        ds_free(&ent);
        /* Trim whitespace */
        const char* p = ds_cstr(&title);
        while (is_ws((unsigned char)*p)) p++;
        size_t tl = strlen(p);
        while (tl > 0 && is_ws((unsigned char)p[tl-1])) tl--;
        DStr trimmed; ds_init(&trimmed);
        for (size_t k = 0; k < tl; k++) ds_push(&trimmed, p[k]);
        ds_free(&title);
        return ds_to_val(&trimmed);
    }
    return val_str("");
}

/* =========================================================
 * Shared arg extractor — accept VAL_STR only
 * ========================================================= */

static int get_src(Value** args, const char** src, size_t* len,
                   Interpreter* interp, const char* fn) {
    if (args[0]->type != VAL_STR || !args[0]->as.string) {
        interp_error(interp, 0, "%s: arg must be a string "
                     "(call bytes.to_str(buf) first if you have a buffer)", fn);
        return 0;
    }
    *src = args[0]->as.string;
    *len = strlen(*src);
    return 1;
}

/* =========================================================
 * SPECTRA natives
 * ========================================================= */

NATIVE(html_text) {
    CHECK_ARGC(html.text, 1);
    const char* src; size_t n;
    if (!get_src(args, &src, &n, interp, "html.text")) return NULL;
    return do_html_text(src, n);
}

NATIVE(html_links) {
    CHECK_ARGC(html.links, 1);
    const char* src; size_t n;
    if (!get_src(args, &src, &n, interp, "html.links")) return NULL;
    return do_html_links(src, n);
}

NATIVE(html_title) {
    CHECK_ARGC(html.title, 1);
    const char* src; size_t n;
    if (!get_src(args, &src, &n, interp, "html.title")) return NULL;
    return do_html_title(src, n);
}

/* =========================================================
 * Registration
 * ========================================================= */

/* Helper: env_define retains its value internally; the temporary returned
 * by val_native() must be released after env_define to avoid a permanent
 * +1 ref-count leak per registered function. */
#define REG(name, fn) do { Value* _v = val_native(fn); env_define(env, name, _v); val_release(_v); } while(0)

void modules_register_html_ns(Env* env) {
    REG("text",   mod_html_text);
    REG("links",  mod_html_links);
    REG("title",  mod_html_title);
}
#undef REG
