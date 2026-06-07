#ifndef SPECTRA_UTF8_H
#define SPECTRA_UTF8_H

#include <stdint.h>

/* Count UTF-8 codepoints (not bytes) in a null-terminated string */
int utf8_len(const char* s);

/* Get codepoint at index i (0-based), store UTF-8 bytes + null in out[5].
 * Returns byte length of that codepoint, or -1 if out of bounds. */
int utf8_char_at(const char* s, int index, char out[5]);

/* Encode a Unicode codepoint to UTF-8 bytes in buf (max 4 bytes + null).
 * Returns number of bytes written (1-4). */
int utf8_encode(uint32_t cp, char buf[5]);

/* Decode first codepoint from *s, advance *s past it.
 * Returns the codepoint value (0 on null terminator). */
uint32_t utf8_decode(const char** s);

/* Convert string to upper-case (Latin-1 extended aware).
 * out_size includes the null terminator. */
void utf8_to_upper(const char* in, char* out, int out_size);

/* Convert string to lower-case (Latin-1 extended aware). */
void utf8_to_lower(const char* in, char* out, int out_size);

#endif /* SPECTRA_UTF8_H */
