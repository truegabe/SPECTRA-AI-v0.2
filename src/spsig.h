/* spsig.h — SHA-256, HMAC-SHA256, and SPECTRA source-signature helpers.
 *
 * Used by the capability/trust ladder to verify that a .sp program received
 * from a peer was signed by a key in your trust set.  The signed-source
 * format is:
 *
 *   # spectra-sig: <peer_name> <hex_signature>
 *   <... rest of program ...>
 *
 * `hex_signature` is the lowercase-hex HMAC-SHA256 of the bytes after the
 * sig header (one line, terminated by '\n').  Peer keys + granted
 * capabilities live in `~/.spectra/trust.json` (or `.spectra_trust.json`
 * in the cwd).
 */

#ifndef SPECTRA_SPSIG_H
#define SPECTRA_SPSIG_H

#include <stdint.h>
#include <stddef.h>

/* =========================================================================
 * SHA-256 / HMAC-SHA256
 * ======================================================================= */

#define SHA256_DIGEST_SIZE 32
#define SHA256_BLOCK_SIZE  64

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  buf[SHA256_BLOCK_SIZE];
    size_t   buflen;
} SHA256Ctx;

void sha256_init(SHA256Ctx* c);
void sha256_update(SHA256Ctx* c, const uint8_t* data, size_t len);
void sha256_final(SHA256Ctx* c, uint8_t out[SHA256_DIGEST_SIZE]);

/* HMAC-SHA256(key, msg) → out[32] */
void hmac_sha256(const uint8_t* key, size_t key_len,
                 const uint8_t* msg, size_t msg_len,
                 uint8_t out[SHA256_DIGEST_SIZE]);

/* Hex-encode 32 bytes into a 65-char buf (64 hex chars + NUL). */
void hex_encode(const uint8_t* in, size_t in_len, char* out);

/* =========================================================================
 * Source-signature parsing
 * ======================================================================= */

/* Parse the first line of `src` for `# spectra-sig: <peer> <hex>`.
 * On success returns 1 and fills peer_out (up to 63 chars) and sig_out
 * (exactly 64 hex chars + NUL).  Sets *body_offset to the start of the
 * body (the byte immediately after the header line's '\n').  Returns 0
 * if no sig header is present. */
int spsig_parse_header(const char* src,
                       char  peer_out[64],
                       char  sig_out[65],
                       size_t* body_offset);

/* Verify that the body of `src` matches `expected_sig_hex` under HMAC
 * with `key`.  Returns 1 on match, 0 otherwise. */
int spsig_verify(const char* src, size_t body_offset,
                 const char* expected_sig_hex,
                 const uint8_t* key, size_t key_len);

/* Sign the body of `src` (everything after `body_offset`) using `key`,
 * writing the hex signature into `sig_out` (65 chars). */
void spsig_sign(const char* src, size_t body_offset,
                const uint8_t* key, size_t key_len,
                char sig_out[65]);

/* =========================================================================
 * Replay protection — nonce + timestamp.
 *
 * Signed bodies must begin with a "# spectra-nonce: <hex16> <unix_ts>" line.
 * The verifier rejects:
 *   • timestamps older than SPSIG_MAX_AGE_SEC (default 300s)
 *   • timestamps from the future by more than SPSIG_FUTURE_SKEW_SEC (60s)
 *   • any nonce already seen within the LRU window (128 entries)
 * Returns 1 on accept, 0 on reject (and prints the reason to stderr).
 *
 * Bodies missing the nonce line are accepted only when strict_nonce == 0
 * (legacy compatibility mode); --signed always passes strict_nonce == 1.
 * ======================================================================= */

#define SPSIG_MAX_AGE_SEC      300
#define SPSIG_FUTURE_SKEW_SEC   60
#define SPSIG_NONCE_LRU_SIZE   128

int spsig_check_nonce_and_ts(const char* body, int strict_nonce);

/* Build a nonce+ts line into `out` (caller-supplied buffer >= 80 bytes).
 * Returns the number of bytes written (excluding NUL). */
int  spsig_emit_nonce_line(char* out, size_t cap);

#endif /* SPECTRA_SPSIG_H */
