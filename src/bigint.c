/* Arbitrary-precision signed integers for SPECTRA (VAL_BIGINT).
 *
 * Magnitude: little-endian array of uint32_t limbs, base 2^32, normalized so
 * there are no leading-zero limbs (len shrinks to fit; zero => len 0, sign 0).
 * Division uses bit-by-bit binary long division — simple and provably correct;
 * fast enough for the factorials / determinants this enables.  Everything
 * allocates a fresh result and never mutates its inputs. */
#include "bigint.h"
#include <stdlib.h>
#include <string.h>

/* ---- allocation / normalization ---- */

static BigInt* bi_alloc(int cap) {
    BigInt* a = (BigInt*)malloc(sizeof(BigInt));
    if (!a) return NULL;
    if (cap < 1) cap = 1;
    a->limbs = (uint32_t*)calloc((size_t)cap, sizeof(uint32_t));
    if (!a->limbs) { free(a); return NULL; }
    a->len = 0;
    a->cap = cap;
    a->sign = 0;
    return a;
}

void bigint_free(BigInt* a) {
    if (!a) return;
    free(a->limbs);
    free(a);
}

/* Drop leading-zero limbs; fix sign of zero. */
static void bi_normalize(BigInt* a) {
    while (a->len > 0 && a->limbs[a->len - 1] == 0) a->len--;
    if (a->len == 0) a->sign = 0;
    else if (a->sign == 0) a->sign = 1;
}

static int bi_ensure(BigInt* a, int cap) {
    if (a->cap >= cap) return 1;
    int nc = a->cap;
    while (nc < cap) nc *= 2;
    uint32_t* nb = (uint32_t*)realloc(a->limbs, (size_t)nc * sizeof(uint32_t));
    if (!nb) return 0;
    for (int i = a->cap; i < nc; i++) nb[i] = 0;
    a->limbs = nb;
    a->cap = nc;
    return 1;
}

BigInt* bigint_copy(const BigInt* a) {
    if (!a) return NULL;
    BigInt* r = bi_alloc(a->len > 0 ? a->len : 1);
    if (!r) return NULL;
    r->sign = a->sign;
    r->len  = a->len;
    for (int i = 0; i < a->len; i++) r->limbs[i] = a->limbs[i];
    return r;
}

int bigint_is_zero(const BigInt* a) { return !a || a->len == 0; }

/* ---- conversion ---- */

BigInt* bigint_from_i64(int64_t v) {
    BigInt* a = bi_alloc(2);
    if (!a) return NULL;
    uint64_t mag;
    if (v < 0) { a->sign = -1; mag = (uint64_t)(-(v + 1)) + 1ULL; }  /* avoids INT64_MIN UB */
    else if (v > 0) { a->sign = 1; mag = (uint64_t)v; }
    else { a->sign = 0; mag = 0; }
    a->limbs[0] = (uint32_t)(mag & 0xFFFFFFFFULL);
    a->limbs[1] = (uint32_t)(mag >> 32);
    a->len = 2;
    bi_normalize(a);
    return a;
}

int bigint_fits_i64(const BigInt* a) {
    if (!a) return 0;
    if (a->len > 2) return 0;
    uint64_t mag = 0;
    if (a->len >= 1) mag |= (uint64_t)a->limbs[0];
    if (a->len == 2) mag |= ((uint64_t)a->limbs[1]) << 32;
    if (a->sign >= 0) return mag <= (uint64_t)INT64_MAX;
    return mag <= ((uint64_t)INT64_MAX + 1ULL);   /* INT64_MIN magnitude */
}

int64_t bigint_to_i64(const BigInt* a) {
    uint64_t mag = 0;
    if (a->len >= 1) mag |= (uint64_t)a->limbs[0];
    if (a->len >= 2) mag |= ((uint64_t)a->limbs[1]) << 32;
    if (a->sign < 0) {
        if (mag == (uint64_t)INT64_MAX + 1ULL) return INT64_MIN;
        return -(int64_t)mag;
    }
    return (int64_t)mag;
}

double bigint_to_double(const BigInt* a) {
    double d = 0.0;
    for (int i = a->len - 1; i >= 0; i--) d = d * 4294967296.0 + (double)a->limbs[i];
    return a->sign < 0 ? -d : d;
}

/* ---- magnitude comparison / add / sub (ignore sign) ---- */

static int mag_cmp(const BigInt* a, const BigInt* b) {
    if (a->len != b->len) return a->len < b->len ? -1 : 1;
    for (int i = a->len - 1; i >= 0; i--)
        if (a->limbs[i] != b->limbs[i]) return a->limbs[i] < b->limbs[i] ? -1 : 1;
    return 0;
}

static BigInt* mag_add(const BigInt* a, const BigInt* b) {
    int n = (a->len > b->len ? a->len : b->len) + 1;
    BigInt* r = bi_alloc(n);
    if (!r) return NULL;
    uint64_t carry = 0;
    for (int i = 0; i < n; i++) {
        uint64_t s = carry;
        if (i < a->len) s += a->limbs[i];
        if (i < b->len) s += b->limbs[i];
        r->limbs[i] = (uint32_t)(s & 0xFFFFFFFFULL);
        carry = s >> 32;
    }
    r->len = n;
    r->sign = 1;
    bi_normalize(r);
    return r;
}

/* requires mag(a) >= mag(b) */
static BigInt* mag_sub(const BigInt* a, const BigInt* b) {
    BigInt* r = bi_alloc(a->len);
    if (!r) return NULL;
    int64_t borrow = 0;
    for (int i = 0; i < a->len; i++) {
        int64_t s = (int64_t)a->limbs[i] - borrow - (i < b->len ? (int64_t)b->limbs[i] : 0);
        if (s < 0) { s += 0x100000000LL; borrow = 1; } else borrow = 0;
        r->limbs[i] = (uint32_t)s;
    }
    r->len = a->len;
    r->sign = 1;
    bi_normalize(r);
    return r;
}

/* ---- signed add / sub ---- */

BigInt* bigint_add(const BigInt* a, const BigInt* b) {
    if (a->sign == 0) return bigint_copy(b);
    if (b->sign == 0) return bigint_copy(a);
    if (a->sign == b->sign) {
        BigInt* r = mag_add(a, b);
        if (r && r->len) r->sign = a->sign;
        return r;
    }
    int c = mag_cmp(a, b);
    if (c == 0) return bi_alloc(1);          /* a + (-a) = 0 */
    if (c > 0) { BigInt* r = mag_sub(a, b); if (r && r->len) r->sign = a->sign; return r; }
    BigInt* r = mag_sub(b, a); if (r && r->len) r->sign = b->sign; return r;
}

BigInt* bigint_neg(const BigInt* a) {
    BigInt* r = bigint_copy(a);
    if (r) r->sign = -r->sign;
    return r;
}

BigInt* bigint_abs(const BigInt* a) {
    BigInt* r = bigint_copy(a);
    if (r && r->sign < 0) r->sign = 1;
    return r;
}

BigInt* bigint_sub(const BigInt* a, const BigInt* b) {
    BigInt nb = *b;
    nb.sign = -b->sign;
    return bigint_add(a, &nb);
}

int bigint_cmp(const BigInt* a, const BigInt* b) {
    if (a->sign != b->sign) return a->sign < b->sign ? -1 : 1;
    if (a->sign == 0) return 0;
    int c = mag_cmp(a, b);
    return a->sign < 0 ? -c : c;
}

/* ---- multiply (schoolbook) ---- */

BigInt* bigint_mul(const BigInt* a, const BigInt* b) {
    if (a->sign == 0 || b->sign == 0) return bi_alloc(1);
    int n = a->len + b->len;
    BigInt* r = bi_alloc(n);
    if (!r) return NULL;
    for (int i = 0; i < a->len; i++) {
        uint64_t carry = 0;
        uint64_t ai = a->limbs[i];
        for (int j = 0; j < b->len; j++) {
            uint64_t cur = (uint64_t)r->limbs[i + j] + ai * (uint64_t)b->limbs[j] + carry;
            r->limbs[i + j] = (uint32_t)(cur & 0xFFFFFFFFULL);
            carry = cur >> 32;
        }
        r->limbs[i + b->len] += (uint32_t)carry;
    }
    r->len = n;
    r->sign = a->sign * b->sign;
    bi_normalize(r);
    return r;
}

/* ---- bit helpers for division ---- */

static int mag_bitlen(const BigInt* a) {
    if (a->len == 0) return 0;
    uint32_t top = a->limbs[a->len - 1];
    int bits = (a->len - 1) * 32;
    while (top) { bits++; top >>= 1; }
    return bits;
}

static int mag_getbit(const BigInt* a, int bit) {
    int limb = bit >> 5, off = bit & 31;
    if (limb >= a->len) return 0;
    return (a->limbs[limb] >> off) & 1u;
}

static void mag_setbit(BigInt* a, int bit) {
    int limb = bit >> 5, off = bit & 31;
    if (limb >= a->cap && !bi_ensure(a, limb + 1)) return;   /* guard capacity */
    if (limb >= a->len) a->len = limb + 1;
    a->limbs[limb] |= (1u << off);
}

static void mag_shl1(BigInt* a) {           /* in place magnitude << 1 */
    uint32_t carry = 0;
    for (int i = 0; i < a->len; i++) {
        uint32_t nc = a->limbs[i] >> 31;
        a->limbs[i] = (a->limbs[i] << 1) | carry;
        carry = nc;
    }
    if (carry) {
        /* the new high limb may exceed current capacity — grow first.  Without
         * this, dividing operands of similar limb-count overflows the heap
         * buffer (the running remainder briefly needs one extra limb). */
        if (!bi_ensure(a, a->len + 1)) return;   /* OOM: best effort, drop carry */
        a->limbs[a->len] = carry;
        a->len++;
    }
}

/* Truncated-toward-zero division via binary long division. */
BigInt* bigint_divmod(const BigInt* a, const BigInt* b, BigInt** rem) {
    if (b->sign == 0) { if (rem) *rem = NULL; return NULL; }   /* div by zero */
    int abits = mag_bitlen(a);
    BigInt* q = bi_alloc(a->len > 0 ? a->len : 1);
    BigInt* r = bi_alloc(a->len > 0 ? a->len : 1);
    if (!q || !r) { bigint_free(q); bigint_free(r); if (rem) *rem = NULL; return NULL; }
    /* treat operands as magnitudes */
    BigInt bm = *b; bm.sign = 1;
    for (int i = abits - 1; i >= 0; i--) {
        mag_shl1(r);
        if (mag_getbit(a, i)) {
            if (r->len == 0) { r->len = 1; }
            r->limbs[0] |= 1u;
        }
        bi_normalize(r);
        if (mag_cmp(r, &bm) >= 0) {
            BigInt* nr = mag_sub(r, &bm);
            bigint_free(r);
            r = nr;
            if (!bi_ensure(q, (i >> 5) + 1)) { /* best effort */ }
            mag_setbit(q, i);
        }
    }
    q->sign = 1; bi_normalize(q);
    r->sign = 1; bi_normalize(r);
    /* apply signs: quotient sign = a->sign*b->sign; remainder sign = a->sign */
    if (q->len) q->sign = a->sign * b->sign;
    if (r->len) r->sign = a->sign;
    if (rem) *rem = r; else bigint_free(r);
    return q;
}

BigInt* bigint_pow_u64(const BigInt* base, uint64_t exp) {
    BigInt* result = bigint_from_i64(1);
    BigInt* b = bigint_copy(base);
    if (!result || !b) { bigint_free(result); bigint_free(b); return NULL; }
    while (exp > 0) {
        if (exp & 1ULL) {
            BigInt* t = bigint_mul(result, b);
            bigint_free(result);
            result = t;
        }
        exp >>= 1;
        if (exp) {
            BigInt* t = bigint_mul(b, b);
            bigint_free(b);
            b = t;
        }
    }
    bigint_free(b);
    return result;
}

/* ---- decimal string ---- */

char* bigint_to_string(const BigInt* a) {
    if (a->len == 0) { char* s = (char*)malloc(2); s[0] = '0'; s[1] = '\0'; return s; }
    /* repeatedly divide the magnitude by 1e9, collecting 9-digit chunks */
    BigInt* cur = bigint_abs(a);
    /* We emit exactly 9 chars per base-1e9 chunk; chunk count = ceil(digits/9)
     * where digits <= ceil(len*9.633).  cap = len*10 + 32 covers the rounding
     * slack for every len (a 2-limb value is 20 digits -> 3 chunks -> 27 chars,
     * which the old len*10+4=24 overflowed). */
    int cap = a->len * 10 + 32;
    char* tmp = (char*)malloc((size_t)cap);
    int ti = 0;
    BigInt* div = bigint_from_i64(1000000000);
    while (cur->len > 0) {
        BigInt* rem = NULL;
        BigInt* q = bigint_divmod(cur, div, &rem);
        uint32_t chunk = rem && rem->len ? rem->limbs[0] : 0;
        bigint_free(rem);
        bigint_free(cur);
        cur = q;
        /* emit 9 digits little-endian (will reverse later) */
        for (int k = 0; k < 9; k++) {
            tmp[ti++] = (char)('0' + (chunk % 10));
            chunk /= 10;
        }
    }
    bigint_free(div);
    bigint_free(cur);
    /* strip leading zeros (which are at the high end == end of tmp) */
    while (ti > 1 && tmp[ti - 1] == '0') ti--;
    int neg = (a->sign < 0) ? 1 : 0;
    char* out = (char*)malloc((size_t)(ti + neg + 1));
    int oi = 0;
    if (neg) out[oi++] = '-';
    for (int i = ti - 1; i >= 0; i--) out[oi++] = tmp[i];
    out[oi] = '\0';
    free(tmp);
    return out;
}

BigInt* bigint_from_string(const char* s) {
    if (!s) return NULL;
    int neg = 0;
    const char* p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '+') p++;
    else if (*p == '-') { neg = 1; p++; }
    if (!(*p >= '0' && *p <= '9')) return NULL;
    BigInt* acc = bigint_from_i64(0);
    BigInt* ten = bigint_from_i64(10);
    for (; *p; p++) {
        if (*p < '0' || *p > '9') { bigint_free(acc); bigint_free(ten); return NULL; }
        BigInt* m = bigint_mul(acc, ten);
        bigint_free(acc);
        BigInt* d = bigint_from_i64(*p - '0');
        acc = bigint_add(m, d);
        bigint_free(m);
        bigint_free(d);
    }
    bigint_free(ten);
    if (neg && acc->len) acc->sign = -1;
    return acc;
}
