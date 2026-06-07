/* capability.h — capability-based security for SPECTRA native calls.
 *
 * Each native function can be tagged with a capability name (e.g. "io",
 * "net", "exec", "cortex").  At runtime, the Interpreter / VM holds an
 * active CapSet.  Before invoking a native, the runtime looks up the
 * native's capability and refuses the call if it isn't granted.
 *
 * Modes:
 *   unrestricted = 1  (default)  — all native calls allowed; `requires`
 *                                  declarations are recorded but not enforced.
 *   unrestricted = 0  (strict)   — only natives whose capability is in
 *                                  the active set may be called.  Pure
 *                                  natives (no registered capability)
 *                                  are always allowed.
 *
 * Strict mode is triggered by either:
 *   • `spectra run --untrusted ...` (CLI)
 *   • a `requires X, Y` declaration in the source (when the program
 *     wants to assert exactly what it needs).
 *
 * Capability groups currently defined:
 *   "io"       — file read/write, io.*, os.read/write/append/exists/remove
 *   "net"      — http.*
 *   "exec"     — os.system, os.exit, os.mkdir
 *   "env"      — os.env / os.getenv
 *   "cortex"   — broadcast, cortex_send, listen
 *   "ffi"      — raw_alloc, raw_free (untyped memory)
 *
 * Native functions not in the registry are treated as "pure" and always
 * allowed (math.*, len, tostr, list/dict constructors, regex, string ops).
 */

#ifndef SPECTRA_CAPABILITY_H
#define SPECTRA_CAPABILITY_H

#include "value.h"

#define CAP_MAX        32   /* max distinct caps in an active set */
#define CAP_NAME_LEN   32

typedef struct {
    char caps[CAP_MAX][CAP_NAME_LEN];
    int  count;
    int  restricted;       /* 0 = permissive (allow all), 1 = enforce */
    int  locked;           /* 1 = no further grants accepted; `requires X`
                              and even `requires *` in source become a no-op.
                              Set by --untrusted to make the sandbox
                              tamper-proof against a malicious source. */
} CapSet;

/* -------------------------------------------------------------------------
 * Registry (process-global) — native fn ptr → capability name.
 * ---------------------------------------------------------------------- */

/* Tag a native function with a capability name.  Calling code is expected
 * to do this once at module-registration time.  Untagged natives are
 * treated as pure / always-allowed. */
void cap_register(NativeFn fn, const char* cap);

/* Look up a native's capability.  Returns NULL for untagged natives. */
const char* cap_of(NativeFn fn);

/* -------------------------------------------------------------------------
 * Active set (per Interpreter / VM)
 * ---------------------------------------------------------------------- */

void cap_set_init(CapSet* cs);
/* Add a capability name to the active set.  Refuses if the set is
 * `locked` — so a source's `requires X` can never widen an externally
 * imposed sandbox.  Use cap_set_grant_trusted() for caller-controlled
 * widening (e.g. the trust ladder for --signed). */
void cap_set_grant(CapSet* cs, const char* cap);
/* Grant a capability bypassing the `locked` flag — only callers that
 * own the policy (the CLI, the trust ladder) should use this. */
void cap_set_grant_trusted(CapSet* cs, const char* cap);
/* Switch to strict mode (no caps allowed unless explicitly granted). */
void cap_set_restrict(CapSet* cs);
/* Lock the set against future grants (used by --untrusted to prevent
 * source-level `requires *` from re-opening the sandbox). */
void cap_set_lock(CapSet* cs);
/* Returns 1 if `cap` is granted (or if the set is permissive). */
int  cap_set_allows(const CapSet* cs, const char* cap);

/* Convenience: is this native call permitted under this active set? */
int  cap_set_allows_native(const CapSet* cs, NativeFn fn);

/* Returns 1 if `cap` is one of the recognised capability names.  Used by
 * the parser to warn on typos like `requires excec`.  The list is built
 * from cap_register() calls so it includes every capability the runtime
 * actually understands. */
int  cap_is_known(const char* cap);

/* Trust-file path guard.  Returns 1 if `path` looks like it points at a
 * SPECTRA trust file (matches `*.spectra/trust.json` or
 * `.spectra_trust.json`).  Callers should pair this with a check that
 * the current active set includes `trust_admin` before allowing any
 * read/write to such a path.
 *
 * Note: this is a path-name heuristic, not a real reference-monitor.
 * Following symlinks, hardlinks, or relative paths via cwd can fool it.
 * Treat it as defence-in-depth, not a perimeter.                       */
int  cap_path_is_trust_file(const char* path);

/* Convenience: should this (cap, path) pair be allowed in `cs`?
 * Returns 1 if allowed, 0 if it touches the trust file without
 * trust_admin. */
int  cap_set_allows_path(const CapSet* cs, const char* cap, const char* path);

#endif /* SPECTRA_CAPABILITY_H */
