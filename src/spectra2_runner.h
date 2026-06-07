#ifndef SPECTRA2_RUNNER_H
#define SPECTRA2_RUNNER_H

/*
 * run_spectra2 — run the spectra2.sp entry point through the interpreter.
 * entry_point : path to self_hosted/spectra2.sp
 * source_dir  : directory to set as source_dir for relative imports ("self_hosted")
 * Returns 0 on success, 1 on error.
 */
int run_spectra2(const char* entry_point, const char* source_dir);

#endif /* SPECTRA2_RUNNER_H */
