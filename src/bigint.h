#ifndef SPECTRA_BIGINT_H
#define SPECTRA_BIGINT_H
#include <stdint.h>

/* Arbitrary-precision signed integer.
 *
 * Magnitude is stored little-endian in base 2^32 limbs with no leading-zero
 * limbs (a zero value has len == 0 and sign == 0).  All operations allocate a
 * fresh result; inputs are never mutated.  This type backs SPECTRA's VAL_BIGINT,
 * which the interpreter promotes to automatically when int64 arithmetic would
 * overflow, so user code sees seamless exact integers. */
typedef struct BigInt {
    int       sign;   /* -1, 0, or +1 (0 only when the magnitude is zero)      */
    uint32_t* limbs;  /* little-endian base-2^32 magnitude, no leading zeros   */
    int       len;    /* number of significant limbs                          */
    int       cap;    /* allocated capacity                                   */
} BigInt;

BigInt* bigint_from_i64(int64_t v);
BigInt* bigint_from_string(const char* s);   /* base 10, optional leading '-'; NULL on parse error */
BigInt* bigint_copy(const BigInt* a);
void    bigint_free(BigInt* a);

int     bigint_fits_i64(const BigInt* a);
int64_t bigint_to_i64(const BigInt* a);      /* valid only when bigint_fits_i64 */
double  bigint_to_double(const BigInt* a);
char*   bigint_to_string(const BigInt* a);   /* base 10, caller free()s          */

BigInt* bigint_add(const BigInt* a, const BigInt* b);
BigInt* bigint_sub(const BigInt* a, const BigInt* b);
BigInt* bigint_mul(const BigInt* a, const BigInt* b);
BigInt* bigint_neg(const BigInt* a);
BigInt* bigint_abs(const BigInt* a);
/* Truncated-toward-zero division (matches SPECTRA's int `/` and `%`).
 * Returns quotient; if rem != NULL, *rem receives a fresh remainder.
 * Returns NULL on divide-by-zero (caller reports the error). */
BigInt* bigint_divmod(const BigInt* a, const BigInt* b, BigInt** rem);
BigInt* bigint_pow_u64(const BigInt* base, uint64_t exp);

int     bigint_cmp(const BigInt* a, const BigInt* b);   /* -1, 0, or +1 */
int     bigint_is_zero(const BigInt* a);

#endif /* SPECTRA_BIGINT_H */
