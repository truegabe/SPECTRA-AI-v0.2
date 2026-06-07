#ifndef SPECTRA_MOD_HTML_H
#define SPECTRA_MOD_HTML_H
#include "env.h"

/* Register the built-in "html" module namespace.
 *
 * Extracts visible text, hyperlinks, and the document title from raw HTML.
 * Designed for Common Crawl WARC and Wikipedia HTML dumps.
 * Accepts plain strings (pass bytes.to_str(buf) if you have a buffer).
 *
 *   html.text(page)   → string  — visible text, whitespace-normalised
 *   html.links(page)  → list    — all href= attribute values
 *   html.title(page)  → string  — content of first <title> element
 */
void modules_register_html_ns(Env* env);

#endif /* SPECTRA_MOD_HTML_H */
