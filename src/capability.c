/* capability.c — runtime capability registry + per-context active sets. */

#include "capability.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* =========================================================================
 * Process-global native fn-ptr → capability-name table.
 *
 * Linear-scan lookup.  ~50 entries total in practice, so O(N) is fine and
 * keeps the registration call site trivial.
 * ======================================================================= */

#define CAP_REG_MAX 512

typedef struct {
    NativeFn fn;
    char     cap[CAP_NAME_LEN];
} CapBinding;

static CapBinding g_cap_reg[CAP_REG_MAX];
static int        g_cap_reg_count = 0;

void cap_register(NativeFn fn, const char* cap) {
    if (!fn || !cap) return;
    /* Allow re-registration to update the capability (idempotent) */
    for (int i = 0; i < g_cap_reg_count; i++) {
        if (g_cap_reg[i].fn == fn) {
            strncpy(g_cap_reg[i].cap, cap, CAP_NAME_LEN - 1);
            g_cap_reg[i].cap[CAP_NAME_LEN - 1] = '\0';
            return;
        }
    }
    if (g_cap_reg_count >= CAP_REG_MAX) return;
    g_cap_reg[g_cap_reg_count].fn = fn;
    strncpy(g_cap_reg[g_cap_reg_count].cap, cap, CAP_NAME_LEN - 1);
    g_cap_reg[g_cap_reg_count].cap[CAP_NAME_LEN - 1] = '\0';
    g_cap_reg_count++;
}

const char* cap_of(NativeFn fn) {
    if (!fn) return NULL;
    for (int i = 0; i < g_cap_reg_count; i++)
        if (g_cap_reg[i].fn == fn) return g_cap_reg[i].cap;
    return NULL;   /* untagged → pure */
}

/* =========================================================================
 * Per-context active set
 * ======================================================================= */

void cap_set_init(CapSet* cs) {
    if (!cs) return;
    memset(cs, 0, sizeof(*cs));
    cs->restricted = 0;   /* permissive by default */
}

void cap_set_grant(CapSet* cs, const char* cap) {
    if (!cs || !cap) return;
    /* A locked set refuses all grants — including `*` — so a malicious
     * source cannot widen `--untrusted` by declaring `requires *`. */
    if (cs->locked) {
        fprintf(stderr, "[SPECTRA] refused source-level grant of '%s' "
                        "(sandbox locked by caller)\n", cap);
        return;
    }
    for (int i = 0; i < cs->count; i++)
        if (strcmp(cs->caps[i], cap) == 0) return;
    if (cs->count >= CAP_MAX) return;
    strncpy(cs->caps[cs->count], cap, CAP_NAME_LEN - 1);
    cs->caps[cs->count][CAP_NAME_LEN - 1] = '\0';
    cs->count++;
}

void cap_set_grant_trusted(CapSet* cs, const char* cap) {
    /* Bypass the lock — used by CLI/trust-ladder paths that own the
     * policy decision and want to grant despite a locked set. */
    if (!cs || !cap) return;
    for (int i = 0; i < cs->count; i++)
        if (strcmp(cs->caps[i], cap) == 0) return;
    if (cs->count >= CAP_MAX) return;
    strncpy(cs->caps[cs->count], cap, CAP_NAME_LEN - 1);
    cs->caps[cs->count][CAP_NAME_LEN - 1] = '\0';
    cs->count++;
}

void cap_set_restrict(CapSet* cs) {
    if (cs) cs->restricted = 1;
}

void cap_set_lock(CapSet* cs) {
    if (cs) cs->locked = 1;
}

int cap_set_allows(const CapSet* cs, const char* cap) {
    if (!cs) return 1;
    if (!cs->restricted) return 1;     /* permissive */
    if (!cap)            return 1;     /* pure native */
    /* "*" wildcard means "all capabilities" */
    for (int i = 0; i < cs->count; i++) {
        if (strcmp(cs->caps[i], "*") == 0) return 1;
        if (strcmp(cs->caps[i], cap) == 0) return 1;
    }
    return 0;
}

int cap_set_allows_native(const CapSet* cs, NativeFn fn) {
    return cap_set_allows(cs, cap_of(fn));
}

int cap_path_is_trust_file(const char* path) {
    if (!path) return 0;
    /* Tail-match against either canonical name. */
    size_t n = strlen(path);
    const char* tails[] = { "/.spectra/trust.json",
                            "\\.spectra\\trust.json",
                            ".spectra_trust.json",
                            "/.spectra_trust.json",
                            "\\.spectra_trust.json",
                            NULL };
    for (int i = 0; tails[i]; i++) {
        size_t tl = strlen(tails[i]);
        if (n >= tl && strcmp(path + n - tl, tails[i]) == 0) return 1;
    }
    /* Bare filename uses */
    if (strcmp(path, ".spectra_trust.json") == 0) return 1;
    if (strcmp(path, "trust.json") == 0) return 1;
    /* Match whatever $SPECTRA_TRUST_FILE currently points at — protects
     * non-standard locations (test fixtures, custom trust roots, etc.). */
    const char* env = getenv("SPECTRA_TRUST_FILE");
    if (env && *env && strcmp(path, env) == 0) return 1;
    return 0;
}

int cap_set_allows_path(const CapSet* cs, const char* cap, const char* path) {
    if (!cap_set_allows(cs, cap)) return 0;
    /* trust_admin is enforced UNCONDITIONALLY — even in permissive mode —
     * so accidental writes from trusted-but-careless code can't corrupt
     * the trust file.  The only way to touch a trust path is to either
     * be granted trust_admin explicitly, or to use the unsigned editor /
     * external tools outside SPECTRA. */
    if (cap_path_is_trust_file(path)) {
        int has_admin = 0;
        if (cs) {
            for (int i = 0; i < cs->count; i++) {
                if (strcmp(cs->caps[i], "trust_admin") == 0 ||
                    strcmp(cs->caps[i], "*") == 0) { has_admin = 1; break; }
            }
        }
        if (!has_admin) return 0;
    }
    return 1;
}

int cap_is_known(const char* cap) {
    if (!cap || !*cap) return 0;
    if (strcmp(cap, "*") == 0) return 1;
    /* Built-in caps always recognised, regardless of whether anything's
     * been cap_register()'d yet (the parser may run before registration). */
    static const char* builtin[] = {
        "io", "net", "exec", "env", "cortex", "ffi", "memory",
        "trust_admin", NULL
    };
    for (int i = 0; builtin[i]; i++)
        if (strcmp(builtin[i], cap) == 0) return 1;
    /* Anything that's been registered via cap_register() is also known. */
    for (int i = 0; i < g_cap_reg_count; i++)
        if (strcmp(g_cap_reg[i].cap, cap) == 0) return 1;
    return 0;
}
