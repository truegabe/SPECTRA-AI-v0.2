#ifndef SPECTRA_LSP_H
#define SPECTRA_LSP_H

/* lsp.h — Language Server Protocol server for SPECTRA
 *
 * Call lsp_run() to start the server loop.  It reads JSON-RPC messages
 * from stdin and writes responses to stdout using the standard
 * Content-Length framing used by LSP.
 *
 * The server is single-threaded and processes one message at a time.
 */

void lsp_run(void);

#endif /* SPECTRA_LSP_H */
