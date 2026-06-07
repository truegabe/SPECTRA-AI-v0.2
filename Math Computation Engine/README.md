# Math Computation Engine

A pure-SPECTRA symbolic math engine that **derives** answers — including
solutions to equations it was never explicitly taught — by composing legal
moves and **verifying every step**. It computes; it never stores a result it
did not derive. A wrong answer cannot survive verification.

This is the deterministic core described in the build plan (Phases 1–6). It is
separate from the Algebra Gate brain on purpose: the brain stores and chains
knowledge (and can be fed false facts); the engine only computes, so it is
incapable of being wrong about arithmetic.

## Run it

Double-click **`Math Engine.bat`**, or from this folder:

```
..\spectra.exe math_engine.sp
```

Then type commands at the `math>` prompt.

## Commands

| Command | Example | Result |
|---|---|---|
| `solve` | `solve x^2 + 5x + 6 = 0` | `x = -2,  x = -3` |
| `solve` | `solve x^3 - 6x^2 + 11x - 6 = 0` | `x = 1, 2, 3` (cubic, derived) |
| `solve` | `solve x^3 - 2 = 0` | `x = 1.25992` + complex pair (all roots, Durand-Kerner) |
| `solve` | `solve x^6 - 1 = 0` | all six 6th-roots of unity |
| `solve` | `solve x^2 + 1 = 0` | `x = 0 + 1i, 0 - 1i` (complex) |
| `solve` (rational) | `solve 1/x + 1/(x+1) = 1` | `x = 1.61803, -0.618034` (extraneous roots dropped) |
| `solve` (system) | `solve 2x + 3y = 6, x - y = 1` | `x = 9/5,  y = 4/5` (Gaussian elimination) |
| `diff` | `diff x^2 + 3x` | `2*x + 3` |
| `diff` (partial) | `diff x^2*y wrt x` | `2*x*y` |
| `integrate` | `integrate x^2` | `x^3/3 + C` |
| `integrate` (definite) | `integrate x^2 from 0 to 1` | `1/3` |
| `factor` | `factor x^2 - 9` | `(x - 3)*(x + 3)` |
| `expand` | `expand (x - 1)^4` | `x^4 - 4*x^3 + 6*x^2 - 4*x + 1` |
| `simplify` | `simplify 2x + 3x - x` | `4*x` |
| `eval` | `eval 7 + 6 * 2` | `19` |
| `sbb` | `sbb audit` / `sbb add` / `sbb list` / `sbb check` | Security Black Box (see below) |
| `steps on` / `off` | — | show / hide the derivation |
| `quit` | — | exit |

Rational/fraction answers print as `p/q` (e.g. `-1/3`); irrationals print as decimals.

### More commands

| Command | Example | Result |
|---|---|---|
| `solve` (inequality) | `solve x^2 - 4 > 0` | `x < -2  or  x > 2` |
| `solve` (transcendental) | `solve sin(x) = 0.5` | numerical roots in [-12, 12] |
| `integrate` (definite, numeric) | `integrate exp(-x^2) from -2 to 2` | `1.76416  (numeric)` (Simpson) |
| `diff` (higher order) | `diff x^5 order 3` | `60*x^2` |
| `limit` | `limit sin(x)/x at 0` | `1` |
| `taylor` | `taylor cos(x) order 6` | `1 - 1/2*x^2 + 1/24*x^4 - 1/720*x^6` |
| `factorize` | `factorize 360` | `2^3 * 3^2 * 5` |
| `gcd` / `lcm` | `gcd 48 36` | `12` |
| `isprime` | `isprime 7919` | `true` |
| `factorial` | `factorial 6` | `720` |
| `ncr` / `npr` | `ncr 10 3` | `120` |
| `det` | `det 1 2; 3 4` | `-2` |
| `inv` | `inv 1 2; 3 4` | `[-2 1; 3/2 -1/2]` |
| `transpose` | `transpose 1 2 3; 4 5 6` | `[1 4; 2 5; 3 6]` |
| `matmul` | `matmul 1 2; 3 4 \| 5 6; 7 8` | `[19 22; 43 50]` |
| `eigen` | `eigen 2 1; 1 2` | `lambda = 3, lambda = 1` (2x2 / 3x3) |

Matrices: rows separated by `;`, elements by spaces or commas.

## Brain bridge (HTTP service mode)

The engine can run as an HTTP service so the SPECTRA brain (or anything) can
compute through it:

```
set MATH_PORT=5420
spectra.exe math_engine.sp        # now an HTTP service, not a REPL
```

Then `POST /compute` with the command as the body returns the answer, with the
SBB verdict appended for solves (`[SBB verified]`). The brain (`brain_server.sp`)
auto-forwards any query that starts with a math command word to this service and
relays the computed, certified answer; if the service is down it falls back to
the brain. So the brain *knows about* math (from its 20k sentences) and the
engine *computes* it — and never lies, because every answer is checked against
the Security Black Box.

## How `solve` works (the search + verify loop)

For a polynomial equation it is never handed the answer to:

1. **linear** -> solve directly.
2. **quadratic** -> discriminant: two real / one double / complex pair.
3. **degree 3+** -> *rational-root search + deflation*: test candidate roots
   (Rational Root Theorem), and when one verifies, divide it out (synthetic
   division) and recurse on the smaller polynomial. Zero-constant roots
   (`x` divides the polynomial) are extracted first.
4. **verify** -> every real root is substituted back into the ORIGINAL
   polynomial; anything that does not evaluate to ~0 is rejected.

Turn on `steps` to watch it find a root, deflate, and verify, hop by hop.

## Learning

Every solved equation is stored in `solved_memory.txt` by its canonical
coefficient signature. The next time the same (or algebraically identical)
equation is asked, the answer is recalled instantly — the expensive search is
skipped. This is the seed of the learning loop and the natural hook where the
Algebra Gate brain can later take over storage.

## Security Black Box (SBB)

A sealed, independently-verified reference of certified math — the opposite of
the memory cache. The memory **trusts** the engine and stores whatever it
produced (it makes things fast). The SBB **checks** the engine (it makes things
trustworthy). They are kept separate on purpose.

**The iron rule:** nothing enters the SBB on the engine's word. A fact is
admitted only if a **second, independent method** confirms it:

| Operation | Independent check before admission |
|---|---|
| `solve` | rebuild `(x-r₁)(x-r₂)…` from the roots — must reproduce the input polynomial (also rejects incomplete root sets) |
| `integrate` | differentiate the result — must equal the integrand |
| `diff` | numerical finite-difference — must match the symbolic derivative |
| `factor` | expand the factors — must reproduce the input |
| `expand` | evaluate the original at sample points — must match the expansion |
| `factorize` | multiply the factors back — must equal the original integer |
| `det` | recompute by Gaussian elimination — must match cofactor expansion |
| `inv` | multiply `A · A⁻¹` — must be the identity |
| `eigen` | `det(A − λI)` for each eigenvalue — must be 0 |
| `taylor` | evaluate the series near the centre — must match the function |
| `limit` | re-evaluate at finer resolution — must match |

So a hallucinated or buggy answer fails the second check and **never enters the
box.** The SBB ends up stronger than the engine because it rejected everything
the engine got wrong. The box currently seeds **38 certified facts** spanning
every operation, so the startup audit guards the whole engine, not just solving.

**Three jobs:**
1. **Startup self-audit** — runs the engine against every sealed entry. Any
   mismatch = the engine regressed/was tampered with, reported loudly. (Every
   one of the 5 bugs found during the audit pass would have screamed here.)
2. **Live cross-check** — a solved problem that's in the box is tagged
   `[SBB verified]` or `[SBB CONFLICT: box says …]`.
3. **Integrity seal** — a content hash (`SEAL|…` line in `sbb.dat`). If the
   file is altered out-of-band, the seal won't match and the box is refused —
   silent corruption fails loud.

**Commands:**
```
sbb list                      show all certified entries + their proof method
sbb audit                     re-run the engine against the whole box
sbb add solve x^2 - 4 = 0     certify + seal (only if independently verified)
sbb add integrate x^4         "
sbb check solve x^2 - 4 = 0   solve and compare against the box
```

On first run the box self-seeds with a golden set covering every operation —
and even the seeds pass the same independent verification before they're
sealed. The box lives in `sbb.dat`.

## Files

| File | Role |
|---|---|
| `math_engine.sp` | The engine + SBB + REPL (run this). Top-level script. |
| `mparse.sp` | Expression parser: string -> tree. Import-free. |
| `symmath.sp` | SPECTRA's symbolic math stdlib (diff/integrate/factor/...). |
| `test_parser.sp` | Parser unit test (`..\spectra.exe test_parser.sp`). |
| `solved_memory.txt` | Learned answers — speed cache (created on first solve). |
| `sbb.dat` | Security Black Box — sealed certified reference (created on first run). |

## SPECTRA notes (why the structure is what it is)

- `math_engine.sp` is **run directly, never imported**. SPECTRA crashes on
  two-level `.sp` nesting (an imported `.sp` that itself imports another
  `.sp`), so the engine lives in the top-level script that imports its
  dependencies directly — the same pattern as `brain_chat.sp`.
- `mparse.sp` is **import-free** and builds raw dicts matching symmath's node
  structure, so it can sit alongside symmath without an import conflict.
- All engine `.sp` files are ASCII with CRLF line endings (SPECTRA on Windows
  rejects a UTF-8 BOM and is unreliable with bare-LF endings).
- `var` is a reserved word in SPECTRA — the engine uses `vname`.

## Scope

Handles:
- **Polynomial equations of any degree** — exact rational/zero roots by
  rational-root extraction + deflation, then **Durand-Kerner** numerical
  root-finding for the residual, so *all* roots (rational, irrational, complex)
  are returned. `x^6 - 1` returns all six roots.
- **Systems of linear equations** — Gaussian elimination with partial pivoting
  (comma-separated; needs one equation per unknown).
- **Rational equations** — clears denominators and drops extraneous roots.
- **Calculus** — symbolic differentiation (incl. partial via `wrt`),
  indefinite and definite integration.
- **Algebra** — factor / expand (any binomial power) / simplify.
- **Fraction-aware output.**

Honest limits (natural next moves):
- Transcendental equations (`sin x = x/2`), general symbolic integration by
  parts / substitution beyond the current patterns, and step-by-step proofs are
  not implemented. The search+verify + SBB framework supports adding them.
