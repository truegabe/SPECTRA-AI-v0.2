#ifndef SPECTRA_DEBUGGER_H
#define SPECTRA_DEBUGGER_H

/*
 * debugger.h — DAP (Debug Adapter Protocol) server for SPECTRA.
 *
 * Implements enough DAP over stdin/stdout to support:
 *   - Setting breakpoints by line
 *   - Step over / step into / continue
 *   - Variable inspection
 *   - Stack frames
 *   - Expression evaluation (hover)
 */

/* Start the DAP server loop.
 * argc/argv are the arguments AFTER "debug" (e.g. an optional file path).
 * The file path is normally obtained from the DAP "launch" request.
 * Returns 0 on clean exit, 1 on error. */
int run_debug(int argc, char** argv);

#endif /* SPECTRA_DEBUGGER_H */
