/* ed25519.h — minimal Ed25519 (SUPERCOP/ref10 algorithm) for SPECTRA
 *
 * Key sizes:
 *   Public key:  32 bytes
 *   Private key: 64 bytes (32-byte seed concatenated with 32-byte public key)
 *   Signature:   64 bytes
 *
 * All operations are pure-C, constant-time where feasible.
 * RNG for key generation uses BCryptGenRandom on Windows.
 */

#ifndef SPECTRA_ED25519_H
#define SPECTRA_ED25519_H

#include <stdint.h>
#include <stddef.h>

/* Generate a keypair from a 32-byte random seed.
 * pk[32]  — public key (output)
 * sk[64]  — private key: seed || pk (output)
 * Returns 1 on success, 0 on RNG failure. */
int ed25519_keygen(uint8_t pk[32], uint8_t sk[64]);

/* Sign msg of mlen bytes.
 * sig[64] — detached signature (output)
 * sk[64]  — private key from ed25519_keygen */
void ed25519_sign(uint8_t sig[64],
                  const uint8_t *msg, size_t mlen,
                  const uint8_t sk[64]);

/* Verify a detached signature.
 * Returns 1 if valid, 0 otherwise.
 * sig[64] — signature
 * msg     — original message
 * pk[32]  — public key */
int ed25519_verify(const uint8_t sig[64],
                   const uint8_t *msg, size_t mlen,
                   const uint8_t pk[32]);

#endif /* SPECTRA_ED25519_H */
