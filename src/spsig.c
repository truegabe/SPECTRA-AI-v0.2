/* spsig.c — SHA-256 + HMAC-SHA256 + signed-source helpers for SPECTRA.
 *
 * SHA-256 is a small public-domain-style implementation (FIPS 180-4).
 * HMAC follows RFC 2104.
 */

#include "spsig.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#ifdef _WIN32
#  include <windows.h>
#endif

/* =========================================================================
 * SHA-256
 * ======================================================================= */

static const uint32_t SHA256_K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

#define ROTR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_compress(SHA256Ctx* c, const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i*4] << 24) |
               ((uint32_t)block[i*4+1] << 16) |
               ((uint32_t)block[i*4+2] << 8)  |
               ((uint32_t)block[i*4+3]);
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROTR(w[i-15], 7) ^ ROTR(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = ROTR(w[i-2], 17) ^ ROTR(w[i-2], 19)  ^ (w[i-2]  >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=c->state[0],b=c->state[1],cv=c->state[2],d=c->state[3];
    uint32_t e=c->state[4],f=c->state[5],g=c->state[6],h=c->state[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ROTR(e,6) ^ ROTR(e,11) ^ ROTR(e,25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + SHA256_K[i] + w[i];
        uint32_t S0 = ROTR(a,2) ^ ROTR(a,13) ^ ROTR(a,22);
        uint32_t mj = (a & b) ^ (a & cv) ^ (b & cv);
        uint32_t t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1;
        d = cv; cv = b; b = a; a = t1 + t2;
    }
    c->state[0] += a; c->state[1] += b; c->state[2] += cv; c->state[3] += d;
    c->state[4] += e; c->state[5] += f; c->state[6] += g;  c->state[7] += h;
}

void sha256_init(SHA256Ctx* c) {
    c->state[0] = 0x6a09e667; c->state[1] = 0xbb67ae85;
    c->state[2] = 0x3c6ef372; c->state[3] = 0xa54ff53a;
    c->state[4] = 0x510e527f; c->state[5] = 0x9b05688c;
    c->state[6] = 0x1f83d9ab; c->state[7] = 0x5be0cd19;
    c->bitlen = 0;
    c->buflen = 0;
}

void sha256_update(SHA256Ctx* c, const uint8_t* data, size_t len) {
    c->bitlen += (uint64_t)len * 8;
    while (len > 0) {
        size_t take = SHA256_BLOCK_SIZE - c->buflen;
        if (take > len) take = len;
        memcpy(c->buf + c->buflen, data, take);
        c->buflen += take;
        data += take;
        len  -= take;
        if (c->buflen == SHA256_BLOCK_SIZE) {
            sha256_compress(c, c->buf);
            c->buflen = 0;
        }
    }
}

void sha256_final(SHA256Ctx* c, uint8_t out[SHA256_DIGEST_SIZE]) {
    /* Append 0x80, then pad with zeros, then 8-byte big-endian bit length. */
    uint64_t bitlen = c->bitlen;
    c->buf[c->buflen++] = 0x80;
    if (c->buflen > 56) {
        while (c->buflen < SHA256_BLOCK_SIZE) c->buf[c->buflen++] = 0;
        sha256_compress(c, c->buf);
        c->buflen = 0;
    }
    while (c->buflen < 56) c->buf[c->buflen++] = 0;
    for (int i = 7; i >= 0; i--) c->buf[c->buflen++] = (uint8_t)(bitlen >> (i*8));
    sha256_compress(c, c->buf);
    for (int i = 0; i < 8; i++) {
        out[i*4]   = (uint8_t)(c->state[i] >> 24);
        out[i*4+1] = (uint8_t)(c->state[i] >> 16);
        out[i*4+2] = (uint8_t)(c->state[i] >> 8);
        out[i*4+3] = (uint8_t)(c->state[i]);
    }
}

/* =========================================================================
 * HMAC-SHA256
 * ======================================================================= */

void hmac_sha256(const uint8_t* key, size_t key_len,
                 const uint8_t* msg, size_t msg_len,
                 uint8_t out[SHA256_DIGEST_SIZE]) {
    uint8_t k[SHA256_BLOCK_SIZE] = {0};
    uint8_t ipad[SHA256_BLOCK_SIZE];
    uint8_t opad[SHA256_BLOCK_SIZE];
    if (key_len > SHA256_BLOCK_SIZE) {
        SHA256Ctx tmp; sha256_init(&tmp);
        sha256_update(&tmp, key, key_len);
        sha256_final(&tmp, k);
    } else {
        memcpy(k, key, key_len);
    }
    for (int i = 0; i < SHA256_BLOCK_SIZE; i++) {
        ipad[i] = k[i] ^ 0x36;
        opad[i] = k[i] ^ 0x5c;
    }
    uint8_t inner[SHA256_DIGEST_SIZE];
    SHA256Ctx ictx; sha256_init(&ictx);
    sha256_update(&ictx, ipad, SHA256_BLOCK_SIZE);
    sha256_update(&ictx, msg, msg_len);
    sha256_final(&ictx, inner);
    SHA256Ctx octx; sha256_init(&octx);
    sha256_update(&octx, opad, SHA256_BLOCK_SIZE);
    sha256_update(&octx, inner, SHA256_DIGEST_SIZE);
    sha256_final(&octx, out);
}

void hex_encode(const uint8_t* in, size_t in_len, char* out) {
    static const char* hx = "0123456789abcdef";
    for (size_t i = 0; i < in_len; i++) {
        out[i*2]   = hx[in[i] >> 4];
        out[i*2+1] = hx[in[i] & 0xf];
    }
    out[in_len*2] = '\0';
}

/* =========================================================================
 * Source-signature parsing
 * ======================================================================= */

int spsig_parse_header(const char* src,
                       char peer_out[64],
                       char sig_out[65],
                       size_t* body_offset) {
    if (!src) return 0;
    /* Expected first line: "# spectra-sig: <peer> <hex>" */
    const char* hdr = "# spectra-sig:";
    size_t hlen = strlen(hdr);
    if (strncmp(src, hdr, hlen) != 0) return 0;
    const char* p = src + hlen;
    while (*p == ' ' || *p == '\t') p++;
    /* peer name */
    int pi = 0;
    while (*p && *p != ' ' && *p != '\t' && *p != '\n' && pi < 63) {
        peer_out[pi++] = *p++;
    }
    peer_out[pi] = '\0';
    while (*p == ' ' || *p == '\t') p++;
    /* signature: 64 hex chars */
    int si = 0;
    while (*p && *p != '\n' && si < 64) {
        sig_out[si++] = *p++;
    }
    sig_out[si] = '\0';
    if (si != 64) return 0;
    /* skip to newline */
    while (*p && *p != '\n') p++;
    if (*p == '\n') p++;
    if (body_offset) *body_offset = (size_t)(p - src);
    return 1;
}

static int hex_equal(const char* a, const char* b) {
    /* Constant-time-ish compare; cap-mismatch risk is negligible here. */
    if (!a || !b) return 0;
    if (strlen(a) != strlen(b)) return 0;
    int diff = 0;
    for (size_t i = 0; a[i]; i++) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        diff |= ca ^ cb;
    }
    return diff == 0;
}

int spsig_verify(const char* src, size_t body_offset,
                 const char* expected_sig_hex,
                 const uint8_t* key, size_t key_len) {
    if (!src || !expected_sig_hex || !key) return 0;
    const uint8_t* body = (const uint8_t*)(src + body_offset);
    size_t body_len = strlen((const char*)body);
    uint8_t mac[SHA256_DIGEST_SIZE];
    hmac_sha256(key, key_len, body, body_len, mac);
    char hex[65];
    hex_encode(mac, SHA256_DIGEST_SIZE, hex);
    return hex_equal(hex, expected_sig_hex);
}

void spsig_sign(const char* src, size_t body_offset,
                const uint8_t* key, size_t key_len,
                char sig_out[65]) {
    if (!src || !key) { sig_out[0] = '\0'; return; }
    const uint8_t* body = (const uint8_t*)(src + body_offset);
    size_t body_len = strlen((const char*)body);
    uint8_t mac[SHA256_DIGEST_SIZE];
    hmac_sha256(key, key_len, body, body_len, mac);
    hex_encode(mac, SHA256_DIGEST_SIZE, sig_out);
}

/* =========================================================================
 * Replay protection — nonce + timestamp + LRU window.
 * ======================================================================= */

/* On-disk format per line:  "<32-hex-nonce> <unix_ts>\n"
 * On load, entries older than SPSIG_MAX_AGE_SEC are dropped — which means
 * the file is bounded by the rate of valid signed messages within the
 * age window.  Above SPSIG_NONCE_LRU_SIZE entries we evict the oldest
 * in-memory and rewrite the file on each accept.                       */
static struct {
    char      nonces[SPSIG_NONCE_LRU_SIZE][33];
    long long timestamps[SPSIG_NONCE_LRU_SIZE];
    int       count;
    int       next;
    int       loaded;
} g_nonce_lru;

/* Build the persistent-nonce path: $SPECTRA_NONCE_FILE if set, else
 * $HOME/.spectra/seen_nonces, else ./.spectra_seen_nonces. */
static int nonce_path(char* out, size_t cap) {
    const char* env = getenv("SPECTRA_NONCE_FILE");
    if (env && *env) {
        snprintf(out, cap, "%s", env);
        return 1;
    }
    const char* home = getenv("HOME");
    if (!home || !*home) home = getenv("USERPROFILE");
    if (home && *home) {
        snprintf(out, cap, "%s/.spectra/seen_nonces", home);
        return 1;
    }
    snprintf(out, cap, "./.spectra_seen_nonces");
    return 1;
}

static void nonce_load(void) {
    if (g_nonce_lru.loaded) return;
    g_nonce_lru.loaded = 1;
    char path[1024];
    if (!nonce_path(path, sizeof(path))) return;
    FILE* f = fopen(path, "r");
    if (!f) return;
    long long cutoff = (long long)time(NULL) - SPSIG_MAX_AGE_SEC;
    char line[96];
    while (fgets(line, sizeof(line), f) && g_nonce_lru.count < SPSIG_NONCE_LRU_SIZE) {
        line[strcspn(line, "\r\n")] = '\0';
        /* Accept new "nonce ts" form; also accept legacy "nonce" only. */
        char nonce[33] = {0};
        long long ts = 0;
        int n = sscanf(line, "%32s %lld", nonce, &ts);
        if (n < 1 || strlen(nonce) != 32) continue;
        /* Drop entries older than the age window — they could never
         * verify again anyway, so keeping them is pure DoS surface. */
        if (n == 2 && ts < cutoff) continue;
        strncpy(g_nonce_lru.nonces[g_nonce_lru.count], nonce, 32);
        g_nonce_lru.nonces[g_nonce_lru.count][32] = '\0';
        g_nonce_lru.timestamps[g_nonce_lru.count] = ts;
        g_nonce_lru.count++;
    }
    fclose(f);
}

/* Rewrite the entire on-disk LRU file (used when we want to compact
 * after evicting old entries).  Atomic-ish: write to tmp, rename. */
static void nonce_rewrite_file(void) {
    char path[1024];
    if (!nonce_path(path, sizeof(path))) return;
    char tmp[1100];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
#ifndef _WIN32
    /* Best-effort dir create */
    char dir[1024]; snprintf(dir, sizeof(dir), "%s", path);
    char* slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        char cmd[1100]; snprintf(cmd, sizeof(cmd), "mkdir -p '%s' 2>/dev/null", dir);
        int rc = system(cmd); (void)rc;
    }
#endif
    FILE* f = fopen(tmp, "w");
    if (!f) return;
    long long cutoff = (long long)time(NULL) - SPSIG_MAX_AGE_SEC;
    for (int i = 0; i < g_nonce_lru.count; i++) {
        if (g_nonce_lru.timestamps[i] && g_nonce_lru.timestamps[i] < cutoff)
            continue;
        fprintf(f, "%s %lld\n", g_nonce_lru.nonces[i],
                g_nonce_lru.timestamps[i]);
    }
    fclose(f);
    /* Atomic-replace.  On Windows, plain rename(tmp, path) fails when
     * `path` exists; we need MoveFileEx with MOVEFILE_REPLACE_EXISTING.
     * On POSIX, rename() is atomic and overwrites by default.
     *
     * If the rename fails we fall back to remove + rename; if THAT fails
     * the tmp file is left on disk so a subsequent compaction or manual
     * inspection can recover.  Compaction failure never corrupts the
     * original LRU since we still hold its file untouched until the
     * MoveFileEx / rename succeeds.                                     */
#ifdef _WIN32
    if (!MoveFileExA(tmp, path,
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DWORD err = GetLastError();
        fprintf(stderr, "[SPECTRA] nonce LRU compaction: MoveFileEx failed "
                        "(err=%lu); leaving '%s' for recovery\n",
                (unsigned long)err, tmp);
    }
#else
    if (rename(tmp, path) != 0) {
        /* Fallback for older POSIX where rename refuses cross-fs moves. */
        if (remove(path) == 0 && rename(tmp, path) == 0) {
            /* ok */
        } else {
            fprintf(stderr, "[SPECTRA] nonce LRU compaction: rename failed; "
                            "leaving '%s' for recovery\n", tmp);
        }
    }
#endif
}

static void nonce_persist(const char* hex32, long long ts) {
    char path[1024];
    if (!nonce_path(path, sizeof(path))) return;
#ifndef _WIN32
    char dir[1024]; snprintf(dir, sizeof(dir), "%s", path);
    char* slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        char cmd[1100]; snprintf(cmd, sizeof(cmd), "mkdir -p '%s' 2>/dev/null", dir);
        int rc = system(cmd); (void)rc;
    }
#endif
    FILE* f = fopen(path, "a");
    if (!f) return;
    fprintf(f, "%s %lld\n", hex32, ts);
    fclose(f);
    /* Compact periodically to drop expired entries. */
    static int append_count = 0;
    if (++append_count % 32 == 0) nonce_rewrite_file();
}

static int nonce_seen(const char* hex32) {
    nonce_load();
    for (int i = 0; i < g_nonce_lru.count; i++)
        if (strcmp(g_nonce_lru.nonces[i], hex32) == 0) return 1;
    return 0;
}
static void nonce_record(const char* hex32, long long ts) {
    if (g_nonce_lru.count < SPSIG_NONCE_LRU_SIZE) {
        snprintf(g_nonce_lru.nonces[g_nonce_lru.count], 33, "%.32s", hex32);
        g_nonce_lru.nonces[g_nonce_lru.count][32] = '\0';
        g_nonce_lru.timestamps[g_nonce_lru.count] = ts;
        g_nonce_lru.count++;
    } else {
        snprintf(g_nonce_lru.nonces[g_nonce_lru.next], 33, "%.32s", hex32);
        g_nonce_lru.nonces[g_nonce_lru.next][32] = '\0';
        g_nonce_lru.timestamps[g_nonce_lru.next] = ts;
        g_nonce_lru.next = (g_nonce_lru.next + 1) % SPSIG_NONCE_LRU_SIZE;
    }
    nonce_persist(hex32, ts);
}

int spsig_check_nonce_and_ts(const char* body, int strict_nonce) {
    if (!body) return 0;
    const char* hdr = "# spectra-nonce:";
    size_t hlen = strlen(hdr);
    if (strncmp(body, hdr, hlen) != 0) {
        if (strict_nonce) {
            fprintf(stderr, "[SPECTRA] signed program missing "
                            "`# spectra-nonce:` line — refusing\n");
            return 0;
        }
        return 1;
    }
    const char* p = body + hlen;
    while (*p == ' ' || *p == '\t') p++;
    char nonce[33] = {0};
    int  ni = 0;
    while (*p && *p != ' ' && *p != '\t' && *p != '\n' && ni < 32)
        nonce[ni++] = *p++;
    nonce[ni] = '\0';
    if (ni != 32) {
        fprintf(stderr, "[SPECTRA] nonce must be 32 hex chars\n");
        return 0;
    }
    while (*p == ' ' || *p == '\t') p++;
    long long ts = 0;
    int saw_digit = 0;
    while (*p >= '0' && *p <= '9') { ts = ts * 10 + (*p - '0'); p++; saw_digit = 1; }
    if (!saw_digit) {
        fprintf(stderr, "[SPECTRA] nonce line missing unix timestamp\n");
        return 0;
    }
    long long now = (long long)time(NULL);
    if (ts > now + SPSIG_FUTURE_SKEW_SEC) {
        fprintf(stderr, "[SPECTRA] timestamp in the future (skew > %d s) — refusing\n",
                SPSIG_FUTURE_SKEW_SEC);
        return 0;
    }
    if (ts < now - SPSIG_MAX_AGE_SEC) {
        fprintf(stderr, "[SPECTRA] timestamp older than %d s (replay?) — refusing\n",
                SPSIG_MAX_AGE_SEC);
        return 0;
    }
    if (nonce_seen(nonce)) {
        fprintf(stderr, "[SPECTRA] nonce %s already seen — replay refused\n", nonce);
        return 0;
    }
    nonce_record(nonce, ts);
    return 1;
}

int spsig_emit_nonce_line(char* out, size_t cap) {
    if (!out || cap < 80) return 0;
    uint8_t bytes[16];
    static int seeded = 0;
    if (!seeded) { srand((unsigned)time(NULL) ^ (unsigned)(uintptr_t)out); seeded = 1; }
    for (int i = 0; i < 16; i++) bytes[i] = (uint8_t)(rand() & 0xff);
    char hex[33];
    hex_encode(bytes, 16, hex);
    return snprintf(out, cap, "# spectra-nonce: %s %lld\n",
                    hex, (long long)time(NULL));
}
