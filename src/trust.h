/* trust.h — Trust ladder for SPECTRA peers.
 *
 * A trust file is a tiny JSON map of peer-name → { key, caps }:
 *
 *   {
 *     "GUBIT": { "key": "deadbeef...", "caps": ["cortex", "io"] },
 *     "Beta":  { "key": "cafebabe...", "caps": ["cortex"] }
 *   }
 *
 * Lookup is by peer name (the first field of the source's `# spectra-sig:`
 * header).  Keys are hex-encoded shared secrets used as HMAC-SHA256 keys.
 *
 * Lookup order:
 *   1. $SPECTRA_TRUST_FILE (if set)
 *   2. ./.spectra_trust.json
 *   3. $HOME/.spectra/trust.json (POSIX) or %USERPROFILE%\.spectra\trust.json
 *
 * On parse failure the table is left empty — callers see no peers.
 */

#ifndef SPECTRA_TRUST_H
#define SPECTRA_TRUST_H

#include "capability.h"

#define TRUST_MAX_PEERS  16
#define TRUST_KEY_MAX    256

/* Signing scheme tag.  Currently only HMAC-SHA256 ships; Ed25519 is the
 * documented migration target — when implemented, peers with
 * `"scheme": "ed25519"` in their trust entry will be verified via
 * Ed25519 over the body, and the "key" field becomes the 32-byte
 * public key (private key lives elsewhere, never in the trust file). */
typedef enum {
    TRUST_SCHEME_HMAC    = 0,  /* HMAC-SHA256, shared-secret (default for now) */
    TRUST_SCHEME_ED25519 = 1   /* placeholder — verify path not yet implemented */
} TrustScheme;

typedef struct {
    char        name[64];
    TrustScheme scheme;
    uint8_t     key[TRUST_KEY_MAX];   /* HMAC: shared secret. Ed25519: pubkey. */
    size_t      key_len;
    CapSet      caps;                 /* capabilities granted to this peer */
} TrustPeer;

typedef struct {
    TrustPeer peers[TRUST_MAX_PEERS];
    int       count;
} TrustTable;

/* Load the trust table from the conventional locations. */
void trust_load(TrustTable* t);

/* Find a peer by name; returns NULL if absent. */
const TrustPeer* trust_find(const TrustTable* t, const char* peer_name);

#endif /* SPECTRA_TRUST_H */
