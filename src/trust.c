/* trust.c — minimal hand-rolled JSON loader for the SPECTRA trust file. */

#include "trust.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* =========================================================================
 * Path discovery
 * ======================================================================= */

static int read_whole(const char* path, char** out_buf) {
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return 0; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    buf[n] = '\0';
    fclose(f);
    *out_buf = buf;
    return 1;
}

static int try_load(const char* path, char** out) {
    if (!path || !*path) return 0;
    return read_whole(path, out);
}

static char* discover_and_read(void) {
    char* buf = NULL;
    /* 1. explicit env var */
    const char* env = getenv("SPECTRA_TRUST_FILE");
    if (env && try_load(env, &buf)) return buf;
    /* 2. cwd */
    if (try_load(".spectra_trust.json", &buf)) return buf;
    /* 3. home directory */
    const char* home = getenv("HOME");
    if (!home || !*home) home = getenv("USERPROFILE");
    if (home && *home) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/.spectra/trust.json", home);
        if (try_load(path, &buf)) return buf;
    }
    return NULL;
}

/* =========================================================================
 * Tiny JSON parser — only the shape we need: { "name": { "key": str,
 * "caps": [str, ...] }, ... }.  Whitespace-tolerant; non-conformant input
 * fails silently and the table stays empty.
 * ======================================================================= */

typedef struct { const char* p; int err; } JsonP;

static void jp_skip(JsonP* j) {
    while (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r' || *j->p == ',') j->p++;
}
static int jp_match(JsonP* j, char c) {
    jp_skip(j);
    if (*j->p == c) { j->p++; return 1; }
    j->err = 1; return 0;
}
static int jp_string(JsonP* j, char* out, size_t cap) {
    jp_skip(j);
    if (*j->p != '"') { j->err = 1; return 0; }
    j->p++;
    size_t i = 0;
    while (*j->p && *j->p != '"') {
        char c = *j->p++;
        if (c == '\\' && *j->p) {
            char e = *j->p++;
            if      (e == 'n') c = '\n';
            else if (e == 't') c = '\t';
            else if (e == '"') c = '"';
            else if (e == '\\') c = '\\';
            else c = e;
        }
        if (i + 1 < cap) out[i++] = c;
    }
    if (*j->p == '"') j->p++;
    out[i < cap ? i : cap - 1] = '\0';
    return 1;
}

/* Decode hex string into bytes; returns byte length, or 0 if odd/invalid. */
static size_t hex_decode(const char* in, uint8_t* out, size_t out_cap) {
    size_t n = 0, len = strlen(in);
    if (len & 1) return 0;
    for (size_t i = 0; i < len && n < out_cap; i += 2) {
        char a = in[i], b = in[i+1];
        int va = (a >= '0' && a <= '9') ? a - '0' :
                 (a >= 'a' && a <= 'f') ? a - 'a' + 10 :
                 (a >= 'A' && a <= 'F') ? a - 'A' + 10 : -1;
        int vb = (b >= '0' && b <= '9') ? b - '0' :
                 (b >= 'a' && b <= 'f') ? b - 'a' + 10 :
                 (b >= 'A' && b <= 'F') ? b - 'A' + 10 : -1;
        if (va < 0 || vb < 0) return 0;
        out[n++] = (uint8_t)((va << 4) | vb);
    }
    return n;
}

static void parse_peer(JsonP* j, TrustPeer* peer) {
    cap_set_init(&peer->caps);
    cap_set_restrict(&peer->caps);
    peer->scheme = TRUST_SCHEME_HMAC;
    jp_match(j, '{');
    while (!j->err) {
        jp_skip(j);
        if (*j->p == '}') { j->p++; return; }
        char field[32];
        if (!jp_string(j, field, sizeof(field))) return;
        jp_match(j, ':');
        if (strcmp(field, "scheme") == 0) {
            char s[32];
            if (!jp_string(j, s, sizeof(s))) return;
            if (strcmp(s, "ed25519") == 0) peer->scheme = TRUST_SCHEME_ED25519;
            else peer->scheme = TRUST_SCHEME_HMAC;
        } else if (strcmp(field, "key") == 0 || strcmp(field, "pubkey") == 0) {
            char hex[TRUST_KEY_MAX * 2 + 2];
            if (!jp_string(j, hex, sizeof(hex))) return;
            peer->key_len = hex_decode(hex, peer->key, TRUST_KEY_MAX);
        } else if (strcmp(field, "caps") == 0) {
            jp_skip(j);
            if (*j->p != '[') { j->err = 1; return; }
            j->p++;
            while (!j->err) {
                jp_skip(j);
                if (*j->p == ']') { j->p++; break; }
                char cap[CAP_NAME_LEN];
                if (!jp_string(j, cap, sizeof(cap))) return;
                cap_set_grant(&peer->caps, cap);
            }
        } else {
            /* skip unknown value — only handle string / array / object */
            jp_skip(j);
            if (*j->p == '"') { char tmp[256]; jp_string(j, tmp, sizeof(tmp)); }
            else if (*j->p == '[' || *j->p == '{') {
                char open = *j->p; char close = (open == '[') ? ']' : '}';
                int depth = 1; j->p++;
                while (*j->p && depth > 0) {
                    if (*j->p == open) depth++;
                    else if (*j->p == close) depth--;
                    j->p++;
                }
            } else {
                while (*j->p && *j->p != ',' && *j->p != '}') j->p++;
            }
        }
        jp_skip(j);
        if (*j->p == ',') { j->p++; continue; }
    }
}

void trust_load(TrustTable* t) {
    if (!t) return;
    memset(t, 0, sizeof(*t));
    char* src = discover_and_read();
    if (!src) return;

    JsonP j = { src, 0 };
    jp_skip(&j);
    if (*j.p != '{') { free(src); return; }
    j.p++;
    while (!j.err && t->count < TRUST_MAX_PEERS) {
        jp_skip(&j);
        if (*j.p == '}') break;
        TrustPeer* peer = &t->peers[t->count];
        if (!jp_string(&j, peer->name, sizeof(peer->name))) break;
        if (!jp_match(&j, ':')) break;
        parse_peer(&j, peer);
        if (j.err) break;
        t->count++;
        jp_skip(&j);
        if (*j.p == ',') { j.p++; continue; }
    }
    free(src);
}

const TrustPeer* trust_find(const TrustTable* t, const char* peer_name) {
    if (!t || !peer_name) return NULL;
    for (int i = 0; i < t->count; i++)
        if (strcmp(t->peers[i].name, peer_name) == 0) return &t->peers[i];
    return NULL;
}
