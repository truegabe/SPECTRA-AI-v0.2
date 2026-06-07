/* audit.c — SPECTRA audit log with 1 MiB rotation */

#include "audit.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <windows.h>
#include <direct.h>   /* _mkdir */
#define MKDIR(p)   _mkdir(p)
#define STAT_T     struct _stat
#define STAT_FN(p, s) _stat((p), (s))
#else
#include <unistd.h>
#define MKDIR(p)   mkdir((p), 0755)
#define STAT_T     struct stat
#define STAT_FN(p, s) stat((p), (s))
#endif

#define AUDIT_MAX_BYTES  (1099511627776L)   /* 1 MiB */

/* ------------------------------------------------------------------ */
/* Resolve the log directory and log path into caller-supplied buffers */
/* ------------------------------------------------------------------ */
static void audit_paths(char* dir_out, size_t dir_cap,
                         char* log_out, size_t log_cap,
                         char* bak_out, size_t bak_cap) {
#ifdef _WIN32
    const char* appdata = getenv("APPDATA");
    if (!appdata || appdata[0] == '\0') appdata = ".";
    snprintf(dir_out, dir_cap, "%s\\spectra",  appdata);
    snprintf(log_out, log_cap, "%s\\spectra\\audit.log",   appdata);
    snprintf(bak_out, bak_cap, "%s\\spectra\\audit.log.1", appdata);
#else
    const char* home = getenv("HOME");
    if (!home || home[0] == '\0') home = ".";
    snprintf(dir_out, dir_cap, "%s/.spectra",  home);
    snprintf(log_out, log_cap, "%s/.spectra/audit.log",   home);
    snprintf(bak_out, bak_cap, "%s/.spectra/audit.log.1", home);
#endif
}

/* ------------------------------------------------------------------ */
/* Ensure the directory exists (single-level mkdir, no recursion)      */
/* ------------------------------------------------------------------ */
static void ensure_dir(const char* dir) {
    STAT_T st;
    if (STAT_FN(dir, &st) != 0) {
        MKDIR(dir);   /* ignore error — if it fails, fopen will fail too */
    }
}

/* ------------------------------------------------------------------ */
void rotate_audit_log(void) {
    char dir[512], log_path[512], bak_path[512];
    audit_paths(dir, sizeof(dir), log_path, sizeof(log_path),
                bak_path, sizeof(bak_path));

    ensure_dir(dir);

    /* Check current log size */
    STAT_T st;
    if (STAT_FN(log_path, &st) != 0) return;  /* doesn't exist yet — nothing to rotate */

    long size = (long)st.st_size;
    if (size < AUDIT_MAX_BYTES) return;  /* under the limit */

    /* Rename audit.log → audit.log.1, overwriting any existing .1 */
#ifdef _WIN32
    /* On Windows, rename() fails if the target exists — remove it first */
    remove(bak_path);
#endif
    rename(log_path, bak_path);
    /* New audit.log will be created on the next audit_log_write call */
}

/* ------------------------------------------------------------------ */
void audit_log_write(const char* event) {
    if (!event) return;

    char dir[512], log_path[512], bak_path[512];
    audit_paths(dir, sizeof(dir), log_path, sizeof(log_path),
                bak_path, sizeof(bak_path));

    ensure_dir(dir);

    FILE* f = fopen(log_path, "a");
    if (!f) return;   /* silently swallow — audit must not crash the runtime */

    /* Timestamp */
    time_t now = time(NULL);
    struct tm* t = localtime(&now);
    if (t) {
        fprintf(f, "[%04d-%02d-%02d %02d:%02d:%02d] %s\n",
                t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
                t->tm_hour, t->tm_min, t->tm_sec,
                event);
    } else {
        fprintf(f, "[?] %s\n", event);
    }

    fclose(f);
}
