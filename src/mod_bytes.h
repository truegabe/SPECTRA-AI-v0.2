#ifndef SPECTRA_MOD_BYTES_H
#define SPECTRA_MOD_BYTES_H
#include "env.h"

/* Register the built-in "bytes" module namespace into env.
 *
 * Provides packed numeric arrays (f32arr / i32arr), raw byte buffers,
 * binary file I/O (read_file / write_file / mmap), and struct-style
 * pack/unpack — the P0 primitives for large graph algebra without the
 * per-element overhead of Specton arrays.
 *
 * Userdata tags produced by this module:
 *   "f32arr"  -> BytesArr*  (float32 packed array)
 *   "i32arr"  -> BytesArr*  (int32   packed array)
 *   "buffer"  -> BytesBuf*  (raw byte buffer; may be a memory-mapped view)
 */
void modules_register_bytes_ns(Env* env);

#endif /* SPECTRA_MOD_BYTES_H */
