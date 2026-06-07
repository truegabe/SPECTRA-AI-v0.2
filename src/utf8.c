#include "utf8.h"
#include <string.h>

/* =========================================================
 * UTF-8 encode / decode
 * ========================================================= */

int utf8_encode(uint32_t cp, char buf[5]) {
    if (cp <= 0x7F) {
        buf[0] = (char)cp;
        buf[1] = '\0';
        return 1;
    } else if (cp <= 0x7FF) {
        buf[0] = (char)(0xC0 | (cp >> 6));
        buf[1] = (char)(0x80 | (cp & 0x3F));
        buf[2] = '\0';
        return 2;
    } else if (cp <= 0xFFFF) {
        buf[0] = (char)(0xE0 | (cp >> 12));
        buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (cp & 0x3F));
        buf[3] = '\0';
        return 3;
    } else if (cp <= 0x10FFFF) {
        buf[0] = (char)(0xF0 | (cp >> 18));
        buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[3] = (char)(0x80 | (cp & 0x3F));
        buf[4] = '\0';
        return 4;
    }
    /* Invalid: encode replacement character U+FFFD */
    buf[0] = (char)0xEF; buf[1] = (char)0xBF; buf[2] = (char)0xBD;
    buf[3] = '\0';
    return 3;
}

uint32_t utf8_decode(const char** s) {
    const unsigned char* p = (const unsigned char*)*s;
    if (!p || *p == 0) return 0;

    uint32_t cp;
    int bytes;

    if ((*p & 0x80) == 0) {
        cp = *p;
        bytes = 1;
    } else if ((*p & 0xE0) == 0xC0) {
        cp = *p & 0x1F;
        bytes = 2;
    } else if ((*p & 0xF0) == 0xE0) {
        cp = *p & 0x0F;
        bytes = 3;
    } else if ((*p & 0xF8) == 0xF0) {
        cp = *p & 0x07;
        bytes = 4;
    } else {
        /* Invalid lead byte — skip one byte, return replacement */
        *s += 1;
        return 0xFFFD;
    }

    for (int i = 1; i < bytes; i++) {
        if ((p[i] & 0xC0) != 0x80) {
            /* Truncated sequence — stop here */
            *s += 1;
            return 0xFFFD;
        }
        cp = (cp << 6) | (p[i] & 0x3F);
    }

    *s += bytes;
    return cp;
}

/* =========================================================
 * utf8_len — count codepoints
 * ========================================================= */

int utf8_len(const char* s) {
    if (!s) return 0;
    int count = 0;
    while (*s) {
        uint32_t cp = utf8_decode(&s);
        (void)cp;
        count++;
    }
    return count;
}

/* =========================================================
 * utf8_char_at — get codepoint at index
 * ========================================================= */

int utf8_char_at(const char* s, int index, char out[5]) {
    if (!s || index < 0) { out[0] = '\0'; return -1; }
    int i = 0;
    const char* p = s;
    while (*p) {
        const char* prev = p;
        uint32_t cp = utf8_decode(&p);
        if (i == index) {
            int blen = (int)(p - prev);
            memcpy(out, prev, (size_t)blen);
            out[blen] = '\0';
            return blen;
        }
        (void)cp;
        i++;
    }
    out[0] = '\0';
    return -1;
}

/* =========================================================
 * Case conversion tables (Latin-1 Supplement U+00C0..U+00FF)
 * Format: pairs { lowercase_cp, uppercase_cp }
 * ========================================================= */

static const uint32_t latin1_upper_table[] = {
    0x00E0, 0x00C0,  /* a grave  -> A grave  */
    0x00E1, 0x00C1,  /* a acute  -> A acute  */
    0x00E2, 0x00C2,  /* a circ   -> A circ   */
    0x00E3, 0x00C3,  /* a tilde  -> A tilde  */
    0x00E4, 0x00C4,  /* a uml    -> A uml    */
    0x00E5, 0x00C5,  /* a ring   -> A ring   */
    0x00E6, 0x00C6,  /* ae       -> AE       */
    0x00E7, 0x00C7,  /* c cedil  -> C cedil  */
    0x00E8, 0x00C8,  /* e grave  -> E grave  */
    0x00E9, 0x00C9,  /* e acute  -> E acute  */
    0x00EA, 0x00CA,  /* e circ   -> E circ   */
    0x00EB, 0x00CB,  /* e uml    -> E uml    */
    0x00EC, 0x00CC,  /* i grave  -> I grave  */
    0x00ED, 0x00CD,  /* i acute  -> I acute  */
    0x00EE, 0x00CE,  /* i circ   -> I circ   */
    0x00EF, 0x00CF,  /* i uml    -> I uml    */
    0x00F0, 0x00D0,  /* eth      -> ETH      */
    0x00F1, 0x00D1,  /* n tilde  -> N tilde  */
    0x00F2, 0x00D2,  /* o grave  -> O grave  */
    0x00F3, 0x00D3,  /* o acute  -> O acute  */
    0x00F4, 0x00D4,  /* o circ   -> O circ   */
    0x00F5, 0x00D5,  /* o tilde  -> O tilde  */
    0x00F6, 0x00D6,  /* o uml    -> O uml    */
    0x00F8, 0x00D8,  /* o stroke -> O stroke */
    0x00F9, 0x00D9,  /* u grave  -> U grave  */
    0x00FA, 0x00DA,  /* u acute  -> U acute  */
    0x00FB, 0x00DB,  /* u circ   -> U circ   */
    0x00FC, 0x00DC,  /* u uml    -> U uml    */
    0x00FD, 0x00DD,  /* y acute  -> Y acute  */
    0x00FE, 0x00DE,  /* thorn    -> THORN    */
    0x00FF, 0x0178,  /* y uml    -> Y uml    */
    0               /* terminator */
};

/* Given a codepoint, return its upper-case equivalent (or same if not in table) */
static uint32_t cp_to_upper(uint32_t cp) {
    /* ASCII fast path */
    if (cp >= 'a' && cp <= 'z') return cp - 32;
    /* Latin-1 table lookup */
    for (int i = 0; latin1_upper_table[i] != 0; i += 2) {
        if (latin1_upper_table[i] == cp) return latin1_upper_table[i + 1];
    }
    return cp;
}

/* Given a codepoint, return its lower-case equivalent (or same if not in table) */
static uint32_t cp_to_lower(uint32_t cp) {
    /* ASCII fast path */
    if (cp >= 'A' && cp <= 'Z') return cp + 32;
    /* Latin-1 table reverse lookup */
    for (int i = 0; latin1_upper_table[i] != 0; i += 2) {
        if (latin1_upper_table[i + 1] == cp) return latin1_upper_table[i];
    }
    return cp;
}

/* =========================================================
 * utf8_to_upper / utf8_to_lower
 * ========================================================= */

void utf8_to_upper(const char* in, char* out, int out_size) {
    if (!in || !out || out_size <= 0) { if (out && out_size > 0) out[0] = '\0'; return; }
    int pos = 0;
    const char* p = in;
    while (*p && pos < out_size - 1) {
        uint32_t cp = utf8_decode(&p);
        if (cp == 0) break;
        uint32_t up = cp_to_upper(cp);
        char buf[5];
        int blen = utf8_encode(up, buf);
        if (pos + blen >= out_size) break;
        memcpy(out + pos, buf, (size_t)blen);
        pos += blen;
    }
    out[pos] = '\0';
}

void utf8_to_lower(const char* in, char* out, int out_size) {
    if (!in || !out || out_size <= 0) { if (out && out_size > 0) out[0] = '\0'; return; }
    int pos = 0;
    const char* p = in;
    while (*p && pos < out_size - 1) {
        uint32_t cp = utf8_decode(&p);
        if (cp == 0) break;
        uint32_t lo = cp_to_lower(cp);
        char buf[5];
        int blen = utf8_encode(lo, buf);
        if (pos + blen >= out_size) break;
        memcpy(out + pos, buf, (size_t)blen);
        pos += blen;
    }
    out[pos] = '\0';
}
