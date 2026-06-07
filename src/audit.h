/* audit.h — SPECTRA audit log with automatic rotation */
#ifndef SPECTRA_AUDIT_H
#define SPECTRA_AUDIT_H

/* rotate_audit_log()
 *
 * Call once at startup (from main).
 *
 * Log path: %APPDATA%\spectra\audit.log  (Windows)
 *           ~/.spectra/audit.log          (other)
 *
 * If the log file is >= 1 MiB it is renamed to audit.log.1
 * (overwriting any existing .1) and a fresh audit.log is started.
 */
void rotate_audit_log(void);

/* audit_log_write(event)
 *
 * Append a timestamped line to the audit log:
 *   [YYYY-MM-DD HH:MM:SS] <event>\n
 *
 * If the log directory does not exist it is created automatically.
 * Failures are silently swallowed — audit must never crash the runtime.
 */
void audit_log_write(const char* event);

#endif /* SPECTRA_AUDIT_H */
