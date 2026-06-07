# SPECTRA

**Spectral Processing Engine for Cognitive Tensor Runtime Architecture.**

A probabilistic programming language where data is modeled as *states* (Spectons)
rather than fixed values — certain, bounded, or probabilistic superpositions.

## Layout
- `src/` — C interpreter & VM
- `runtime/` — C runtime (tensors, memory)
- `compiler/` — Python compiler & interpreter
- `stdlib/` — standard library (.sp)
- `examples/` — example programs (.sp)
- `tests/` — test suite

See `PLAN.md` for the full language design.
