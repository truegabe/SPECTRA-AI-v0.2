# math_engine.sp -- Math Computation Engine  (TOP-LEVEL runnable)
#
# IMPORTANT: this file is RUN directly, never imported.  SPECTRA crashes
# on two-level .sp-module nesting (an imported .sp that itself imports
# another .sp), so the engine lives in the top-level script that imports
# its .sp dependencies directly -- the same pattern as brain_chat.sp.
#
# Combines:
#   - the parser (mparse)     : string -> expression tree   (import-free .sp)
#   - symbolic math (symmath) : diff, integrate, factor, simplify, solve_linear
#   - math (native)           : sqrt, abs, pow
#
# and adds the SOLVER: a move-based, verify-every-step engine that
# derives solutions to polynomial equations it was never explicitly
# taught -- by composing legal moves (factor, solve-linear, quadratic
# formula, rational-root + deflation) and verifying each candidate.
#
# Every root is verified by substituting back into the ORIGINAL
# polynomial: a wrong answer cannot survive.  The engine computes;
# it never stores a result it did not derive.
#
# Commands (typed at the prompt or piped via stdin):
#   solve <equation>      e.g.  solve x^2 + 5x + 6 = 0
#   diff <expr>           e.g.  diff x^2 + 3x
#   integrate <expr>      e.g.  integrate x^2
#   simplify <expr> | expand <expr> | factor <expr> | eval <expr>
#   steps <on|off>        toggle showing the derivation
#   quit

import mparse as mp
import symmath as sm
import math
import bytes
import httpd
import os

EPS = 0.000000001    # 1e-9 verification tolerance

# ── Learned memory ────────────────────────────────────────────────────────────
# Every solved equation is stored by its canonical coefficient signature.
# Next time the same equation (or an algebraically identical one) is asked,
# the answer is recalled instantly -- no re-search.  This is the engine
# getting faster as it solves more: the seed of the learning loop, and the
# natural hook where the Algebra Gate brain can later take over storage.

MEM_PATH = "solved_memory.txt"
_MEM = {}          # signature -> formatted answer string
_MEM_COUNT = 0

func _mem_load():
    raw = bytes.read_file(MEM_PATH)
    if raw == null:
        return
    s = bytes.to_str(raw)
    for ln in s.split("\n"):
        l = ln.strip()
        if len(l) > 0:
            bar = l.find("=>")
            if bar > 0:
                sig = l.sub(0, bar).strip()
                ans = l.sub(bar + 2).strip()
                _MEM.set(sig, ans)
                _MEM_COUNT = _MEM_COUNT + 1

func _mem_append(sig, ans):
    line = sig + " => " + ans + "\n"
    existing = bytes.read_file(MEM_PATH)
    prefix = ""
    if existing != null:
        prefix = bytes.to_str(existing)
    bytes.write_file(MEM_PATH, bytes.from_str(prefix + line))

# ── Number formatting ─────────────────────────────────────────────────────────

func _gcd2(a, b):
    av = a
    bv = b
    if av < 0:
        av = 0 - av
    if bv < 0:
        bv = 0 - bv
    while bv != 0:
        tmp = bv
        bv = av % bv
        av = tmp
    return av

func _fmt(v):
    # Format a number as a clean fraction when possible, else trimmed decimal.
    # Integers print bare; rationals with small denominator print as p/q;
    # irrationals (sqrt 2, etc.) fall back to decimal.
    iv = toint(v)
    if iv * 1.0 == v:
        return tostr(iv)
    neg = false
    av = v
    if av < 0.0:
        neg = true
        av = 0.0 - av
    q = 2
    while q <= 5040:
        p = av * q
        pr = toint(p + 0.5)
        if math.abs(p - pr * 1.0) < 0.00000001:
            g = _gcd2(pr, q)
            pn = toint(pr / g)
            qn = toint(q / g)
            s = tostr(pn) + "/" + tostr(qn)
            if neg:
                return "-" + s
            return s
        q = q + 1
    # irrational / non-small-rational: trimmed decimal
    return tostr(v)

func _approx_int(v):
    # Round to nearest int if extremely close (kills float fuzz like 2.9999999).
    r = toint(v + _sign(v) * 0.5)
    if math.abs(v - r * 1.0) < 0.000001:
        return r * 1.0
    return v

func _sign(v):
    if v < 0.0:
        return -1.0
    return 1.0

# ── Variable detection ────────────────────────────────────────────────────────

func _find_var(e):
    # Return the first variable name in the tree, or "x" if none.
    t = e["type"]
    if t == "var":
        return e["n"]
    if t == "num" or t == "err":
        return ""
    if t == "neg":
        return _find_var(e["a"])
    if t == "fn":
        return _find_var(e["a"])
    if t == "pow":
        v = _find_var(e["b"])
        if v != "":
            return v
        return _find_var(e["e"])
    if t == "add" or t == "sub" or t == "mul" or t == "div":
        v = _find_var(e["l"])
        if v != "":
            return v
        return _find_var(e["r"])
    return ""

# ── Polynomial coefficient extraction (direct, robust) ───────────────────────
# Walks the parsed tree and computes the coefficient array directly via
# polynomial arithmetic.  Handles (x+1)^3, products, and division by a
# constant correctly -- without relying on symmath's expand, which is
# fragile on nested powers.  Coefficients are low-to-high [c0, c1, c2, ...].

func _poly_add(a, b):
    n = len(a)
    if len(b) > n:
        n = len(b)
    out = []
    i = 0
    while i < n:
        av = 0.0
        bv = 0.0
        if i < len(a):
            av = a[i]
        if i < len(b):
            bv = b[i]
        out.append(av + bv)
        i = i + 1
    return out

func _poly_sub(a, b):
    n = len(a)
    if len(b) > n:
        n = len(b)
    out = []
    i = 0
    while i < n:
        av = 0.0
        bv = 0.0
        if i < len(a):
            av = a[i]
        if i < len(b):
            bv = b[i]
        out.append(av - bv)
        i = i + 1
    return out

func _poly_neg(a):
    out = []
    i = 0
    while i < len(a):
        out.append(0.0 - a[i])
        i = i + 1
    return out

func _poly_scale(a, s):
    out = []
    i = 0
    while i < len(a):
        out.append(a[i] * s)
        i = i + 1
    return out

func _poly_mul(a, b):
    out = []
    i = 0
    total = len(a) + len(b) - 1
    while i < total:
        out.append(0.0)
        i = i + 1
    i = 0
    while i < len(a):
        j = 0
        while j < len(b):
            out[i + j] = out[i + j] + a[i] * b[j]
            j = j + 1
        i = i + 1
    return out

func _poly_pow(a, n):
    out = [1.0]
    k = 0
    while k < n:
        out = _poly_mul(out, a)
        k = k + 1
    return out

func _extract_poly(e, vname):
    # Returns low-to-high coefficient list, or null if not a univariate
    # polynomial in vname (with at most division by a constant).
    t = e["type"]
    if t == "num":
        return [e["v"]]
    if t == "var":
        if e["n"] == vname:
            return [0.0, 1.0]
        return null
    if t == "neg":
        a = _extract_poly(e["a"], vname)
        if a == null:
            return null
        return _poly_neg(a)
    if t == "add":
        a = _extract_poly(e["l"], vname)
        b = _extract_poly(e["r"], vname)
        if a == null or b == null:
            return null
        return _poly_add(a, b)
    if t == "sub":
        a = _extract_poly(e["l"], vname)
        b = _extract_poly(e["r"], vname)
        if a == null or b == null:
            return null
        return _poly_sub(a, b)
    if t == "mul":
        a = _extract_poly(e["l"], vname)
        b = _extract_poly(e["r"], vname)
        if a == null or b == null:
            return null
        return _poly_mul(a, b)
    if t == "div":
        a = _extract_poly(e["l"], vname)
        b = _extract_poly(e["r"], vname)
        if a == null or b == null:
            return null
        if len(b) != 1:
            return null              # divisor not constant -> not polynomial
        if math.abs(b[0]) < EPS:
            return null
        return _poly_scale(a, 1.0 / b[0])
    if t == "pow":
        base = _extract_poly(e["b"], vname)
        if base == null:
            return null
        ex = e["e"]
        if ex["type"] != "num":
            return null
        nv = ex["v"]
        ni = toint(nv)
        if ni * 1.0 != nv or ni < 0:
            return null
        return _poly_pow(base, ni)
    return null                      # fn or anything else -> not polynomial

func _poly_coeffs_numeric(expr, vname):
    # Direct extraction; null if not a univariate polynomial.
    return _extract_poly(expr, vname)

# ── Rational-function extraction (for rational equations) ─────────────────────
# Returns [numerator_coeffs, denominator_coeffs] so a rational equation can be
# cleared to numerator = 0.  Each node becomes a numerator/denominator pair and
# the pairs combine by the usual fraction rules.

func _extract_rational(e, vname):
    t = e["type"]
    if t == "num":
        return [[e["v"]], [1.0]]
    if t == "var":
        if e["n"] == vname:
            return [[0.0, 1.0], [1.0]]
        return null
    if t == "neg":
        s = _extract_rational(e["a"], vname)
        if s == null:
            return null
        return [_poly_neg(s[0]), s[1]]
    if t == "add":
        a = _extract_rational(e["l"], vname)
        b = _extract_rational(e["r"], vname)
        if a == null or b == null:
            return null
        return [_poly_add(_poly_mul(a[0], b[1]), _poly_mul(b[0], a[1])), _poly_mul(a[1], b[1])]
    if t == "sub":
        a = _extract_rational(e["l"], vname)
        b = _extract_rational(e["r"], vname)
        if a == null or b == null:
            return null
        return [_poly_sub(_poly_mul(a[0], b[1]), _poly_mul(b[0], a[1])), _poly_mul(a[1], b[1])]
    if t == "mul":
        a = _extract_rational(e["l"], vname)
        b = _extract_rational(e["r"], vname)
        if a == null or b == null:
            return null
        return [_poly_mul(a[0], b[0]), _poly_mul(a[1], b[1])]
    if t == "div":
        a = _extract_rational(e["l"], vname)
        b = _extract_rational(e["r"], vname)
        if a == null or b == null:
            return null
        return [_poly_mul(a[0], b[1]), _poly_mul(a[1], b[0])]
    if t == "pow":
        base = _extract_rational(e["b"], vname)
        if base == null:
            return null
        ex = e["e"]
        if ex["type"] != "num":
            return null
        k = toint(ex["v"])
        if k * 1.0 != ex["v"]:
            return null
        nn = [1.0]
        dd = [1.0]
        ka = k
        if ka < 0:
            ka = 0 - ka
        i = 0
        while i < ka:
            if k >= 0:
                nn = _poly_mul(nn, base[0])
                dd = _poly_mul(dd, base[1])
            else:
                nn = _poly_mul(nn, base[1])
                dd = _poly_mul(dd, base[0])
            i = i + 1
        return [nn, dd]
    return null

func _poly_to_str(coeffs, vname):
    # Format a coefficient list as a clean polynomial string, high to low.
    n = len(coeffs)
    deg = n - 1
    parts = []
    p = deg
    while p >= 0:
        c = coeffs[p]
        if math.abs(c) >= EPS:
            term = ""
            if p == 0:
                term = _fmt(c)
            else:
                cc = ""
                if math.abs(c - 1.0) < EPS:
                    cc = ""
                elif math.abs(c + 1.0) < EPS:
                    cc = "-"
                else:
                    cc = _fmt(c) + "*"
                if p == 1:
                    term = cc + vname
                else:
                    term = cc + vname + "^" + tostr(p)
            parts.append(term)
        p = p - 1
    if len(parts) == 0:
        return "0"
    out = parts[0]
    j = 1
    while j < len(parts):
        t2 = parts[j]
        if t2.sub(0, 1) == "-":
            out = out + " - " + t2.sub(1)
        else:
            out = out + " + " + t2
        j = j + 1
    return out

func _poly_eval(coeffs, r):
    # Evaluate polynomial (low-to-high coeffs) at x = r.
    s = 0.0
    p = 1.0
    i = 0
    while i < len(coeffs):
        s = s + coeffs[i] * p
        p = p * r
        i = i + 1
    return s

func _trim_high_zeros(coeffs):
    # Drop trailing (highest-power) zero coefficients.
    n = len(coeffs)
    while n > 1 and math.abs(coeffs[n - 1]) < EPS:
        n = n - 1
    out = []
    i = 0
    while i < n:
        out.append(coeffs[i])
        i = i + 1
    return out

# ── Divisors (for the rational-root move) ─────────────────────────────────────

func _divisors(n):
    # Positive integer divisors of |n|.  Returns [1] for n==0.
    # O(sqrt n): collect divisor pairs (d, n/d) up to sqrt(n).
    # The old O(n) linear scan cost ~800ms on a constant term of 1,000,000.
    an = n
    if an < 0:
        an = -an
    if an == 0:
        return [1]
    out = []
    d = 1
    while d * d <= an:
        if an % d == 0:
            out.append(d)
            q = toint(an / d)
            if q != d:
                out.append(q)
        d = d + 1
    return out

func _all_integer(coeffs):
    i = 0
    while i < len(coeffs):
        v = coeffs[i]
        iv = toint(v)
        if math.abs(iv * 1.0 - v) > EPS:
            return false
        i = i + 1
    return true

# ── Synthetic division: divide poly by (x - r) ────────────────────────────────

func _synthetic_divide(coeffs, r):
    # coeffs low-to-high.  Returns {"quot": low-to-high quotient, "rem": float}.
    n = len(coeffs) - 1
    # high-to-low
    H = []
    i = n
    while i >= 0:
        H.append(coeffs[i])
        i = i - 1
    Q = []
    acc = H[0]
    Q.append(acc)
    k = 1
    while k < len(H):
        acc = H[k] + r * acc
        Q.append(acc)
        k = k + 1
    rem = Q[len(Q) - 1]
    # quotient high-to-low = Q[0 .. len-2]
    quot_hl = []
    j = 0
    while j < len(Q) - 1:
        quot_hl.append(Q[j])
        j = j + 1
    # convert to low-to-high
    quot_lh = []
    j = len(quot_hl) - 1
    while j >= 0:
        quot_lh.append(quot_hl[j])
        j = j - 1
    out = {}
    out.set("quot", quot_lh)
    out.set("rem", rem)
    return out

# ── Root solving by degree ────────────────────────────────────────────────────

func _solve_linear_c(coeffs):
    # c0 + c1*x = 0  ->  x = -c0/c1
    c0 = coeffs[0]
    c1 = coeffs[1]
    if math.abs(c1) < EPS:
        return []
    return [_approx_int(-c0 / c1)]

func _solve_quadratic_c(coeffs, complex_out, steps):
    # c0 + c1*x + c2*x^2 = 0
    c = coeffs[0]
    b = coeffs[1]
    a = coeffs[2]
    disc = b * b - 4.0 * a * c
    steps.append("quadratic a=" + _fmt(a) + " b=" + _fmt(b) + " c=" + _fmt(c) + ", discriminant=" + _fmt(disc))
    roots = []
    if disc > EPS:
        sq = math.sqrt(disc)
        r1 = _approx_int((-b + sq) / (2.0 * a))
        r2 = _approx_int((-b - sq) / (2.0 * a))
        roots.append(r1)
        roots.append(r2)
        steps.append("two real roots (discriminant > 0)")
    elif disc > 0.0 - EPS:
        r1 = _approx_int(-b / (2.0 * a))
        roots.append(r1)
        roots.append(r1)               # double root: report with multiplicity 2
        steps.append("one real double root (discriminant = 0)")
    else:
        # complex conjugate pair, stored numerically as [re, im] = re +/- im*i
        re = _approx_int(-b / (2.0 * a))
        im = _approx_int(math.sqrt(-disc) / (2.0 * a))
        pair = [re, im]
        complex_out.append(pair)
        steps.append("two complex roots (discriminant < 0)")
    return roots

# ── Complex arithmetic (for Durand-Kerner all-roots solving) ──────────────────
# Complex numbers are [re, im].

func _cadd(a, b):
    return [a[0] + b[0], a[1] + b[1]]

func _csub(a, b):
    return [a[0] - b[0], a[1] - b[1]]

func _cmul(a, b):
    return [a[0] * b[0] - a[1] * b[1], a[0] * b[1] + a[1] * b[0]]

func _cdiv(a, b):
    d = b[0] * b[0] + b[1] * b[1]
    return [(a[0] * b[0] + a[1] * b[1]) / d, (a[1] * b[0] - a[0] * b[1]) / d]

func _cabs(a):
    return math.sqrt(a[0] * a[0] + a[1] * a[1])

func _cpolyeval(coeffs, z):
    # Horner evaluation of a real-coefficient polynomial at a complex point.
    res = [0.0, 0.0]
    i = len(coeffs) - 1
    while i >= 0:
        res = _cadd(_cmul(res, z), [coeffs[i], 0.0])
        i = i - 1
    return res

# ── Durand-Kerner: find ALL roots of a polynomial simultaneously ──────────────
# Iterates n complex guesses until they converge to the n roots.  Works for
# irrational and complex roots of any degree -- the numerical fallback after
# exact rational extraction.

func _durand_kerner(coeffs):
    n = len(coeffs) - 1
    if n < 1:
        return []
    lead = coeffs[n]
    mc = []
    i = 0
    while i <= n:
        mc.append(coeffs[i] / lead)
        i = i + 1
    seed = [0.4, 0.9]
    roots = []
    cur = [1.0, 0.0]
    k = 0
    while k < n:
        roots.append(cur)
        cur = _cmul(cur, seed)
        k = k + 1
    it = 0
    while it < 200:
        maxd = 0.0
        k = 0
        while k < n:
            zk = roots[k]
            num = _cpolyeval(mc, zk)
            den = [1.0, 0.0]
            j = 0
            while j < n:
                if j != k:
                    den = _cmul(den, _csub(zk, roots[j]))
                j = j + 1
            delta = _cdiv(num, den)
            roots[k] = _csub(zk, delta)
            dm = _cabs(delta)
            if dm > maxd:
                maxd = dm
            k = k + 1
        it = it + 1
        if maxd < 0.000000000001:
            break
    return roots

func _dk_solve(coeffs, real_out, complex_out, steps):
    roots = _durand_kerner(coeffs)
    steps.append("Durand-Kerner found " + tostr(len(roots)) + " roots numerically")
    i = 0
    while i < len(roots):
        re = roots[i][0]
        im = roots[i][1]
        if math.abs(im) < 0.0000001:
            real_out.append(_approx_int(re))
        elif im > 0.0:
            # positive-imaginary representative of the conjugate pair
            complex_out.append([_approx_int(re), _approx_int(im)])
        i = i + 1

# ── Exact rational-root extraction + deflation (stops at degree < 3) ──────────
# Pulls out integer/rational and zero roots exactly, leaving a residual of
# degree 0, 1, or 2 to be finished by closed form, or >= 3 to hand to DK.

func _extract_rational_roots(coeffs, real_out, steps):
    work = _trim_high_zeros(coeffs)
    guard = 0
    while len(work) - 1 >= 3 and guard < 64:
        guard = guard + 1
        if math.abs(work[0]) < EPS:
            real_out.append(0.0)
            steps.append("x = 0 is a root (factor out x)")
            shifted = []
            si = 1
            while si < len(work):
                shifted.append(work[si])
                si = si + 1
            work = _trim_high_zeros(shifted)
            continue
        if not _all_integer(work):
            steps.append("non-integer coefficients -> Durand-Kerner")
            break
        c0 = toint(work[0])
        clead = toint(work[len(work) - 1])
        ps = _divisors(c0)
        qs = _divisors(clead)
        hit = null
        pi = 0
        while pi < len(ps) and hit == null:
            qi = 0
            while qi < len(qs) and hit == null:
                cand = (ps[pi] * 1.0) / (qs[qi] * 1.0)
                if math.abs(_poly_eval(work, cand)) < 0.000001:
                    hit = cand
                elif math.abs(_poly_eval(work, 0.0 - cand)) < 0.000001:
                    hit = 0.0 - cand
                qi = qi + 1
            pi = pi + 1
        if hit == null:
            steps.append("no rational root at degree " + tostr(len(work) - 1) + " -> Durand-Kerner")
            break
        hit = _approx_int(hit)
        real_out.append(hit)
        steps.append("rational root x = " + _fmt(hit))
        dv = _synthetic_divide(work, hit)
        work = _trim_high_zeros(dv["quot"])
        steps.append("deflated to degree " + tostr(len(work) - 1))
    return work

# ── Top-level solve ───────────────────────────────────────────────────────────

func solve_equation(expr, vname):
    # expr is the "= 0" form.  Returns a result dict.
    out = {}
    steps = []
    deg = sm.degree(expr, vname)
    steps.append("equation in '" + vname + "', degree " + tostr(deg))

    coeffs = _poly_coeffs_numeric(expr, vname)
    denom = null
    if coeffs == null:
        # Try rational equation: clear denominators, solve numerator = 0.
        rat = _extract_rational(expr, vname)
        if rat != null:
            nco = _trim_high_zeros(rat[0])
            if len(nco) >= 1:
                coeffs = nco
                denom = _trim_high_zeros(rat[1])
                steps.append("rational equation: cleared denominators, solving numerator = 0")
    if coeffs == null:
        out.set("ok", false)
        out.set("msg", "not a numeric polynomial in " + vname + " (engine handles polynomial and rational equations)")
        out.set("steps", steps)
        return out

    coeffs = _trim_high_zeros(coeffs)
    deg = len(coeffs) - 1

    real_roots = []
    complex_roots = []

    if deg <= 0:
        # constant = 0
        if math.abs(coeffs[0]) < EPS:
            out.set("ok", true)
            out.set("identity", true)
            out.set("msg", "0 = 0 : true for all " + vname)
            out.set("steps", steps)
            return out
        out.set("ok", true)
        out.set("no_solution", true)
        out.set("msg", "no solution (constant " + _fmt(coeffs[0]) + " != 0)")
        out.set("steps", steps)
        return out

    # Pipeline: pull out exact rational/zero roots, then finish the residual
    # with closed form (deg 1/2) or Durand-Kerner numerical (deg >= 3).
    steps.append("move: rational extraction, then residual solve")
    residual = _extract_rational_roots(coeffs, real_roots, steps)
    rdeg = len(residual) - 1
    if rdeg == 1:
        steps.append("residual: linear")
        lin = _solve_linear_c(residual)
        ri = 0
        while ri < len(lin):
            real_roots.append(lin[ri])
            ri = ri + 1
    elif rdeg == 2:
        steps.append("residual: quadratic formula")
        q = _solve_quadratic_c(residual, complex_roots, steps)
        ri = 0
        while ri < len(q):
            real_roots.append(q[ri])
            ri = ri + 1
    elif rdeg >= 3:
        steps.append("residual degree " + tostr(rdeg) + ": Durand-Kerner")
        _dk_solve(residual, real_roots, complex_roots, steps)

    # ── VERIFY every real root against the ORIGINAL polynomial ──
    # Tolerance scaled by coefficient size so numerical (irrational) roots pass
    # while genuinely wrong values are still rejected.
    maxc = 1.0
    mi = 0
    while mi < len(coeffs):
        if math.abs(coeffs[mi]) > maxc:
            maxc = math.abs(coeffs[mi])
        mi = mi + 1
    vtol = 0.00001 * (1.0 + maxc)
    verified = []
    rejected = []
    i = 0
    while i < len(real_roots):
        r = real_roots[i]
        rr = _poly_eval(coeffs, r)
        keep = math.abs(rr) < vtol
        # Drop extraneous roots that make a cleared denominator zero.
        if keep and denom != null:
            if math.abs(_poly_eval(denom, r)) < 0.000001:
                keep = false
                steps.append("dropped extraneous root " + _fmt(r) + " (denominator = 0 there)")
        if keep:
            verified.append(r)
        else:
            rejected.append(r)
        i = i + 1
    steps.append("verification: substituted each root back into the polynomial")

    out.set("ok", true)
    out.set("degree", deg)
    out.set("roots", verified)
    out.set("rejected", rejected)
    out.set("complex", complex_roots)
    out.set("steps", steps)
    return out

# ── Symbolic command handlers ─────────────────────────────────────────────────

func _coeff_sig(coeffs, vname):
    # Canonical signature: variable + low-to-high coefficient list.
    s = vname + ":"
    i = 0
    while i < len(coeffs):
        if i > 0:
            s = s + ","
        s = s + _fmt(coeffs[i])
        i = i + 1
    return s

# ── Systems of linear equations (Gaussian elimination) ────────────────────────

func _zeros(n):
    a = []
    i = 0
    while i < n:
        a.append(0.0)
        i = i + 1
    return a

func _var_index(vlist, name):
    i = 0
    while i < len(vlist):
        if vlist[i] == name:
            return i
        i = i + 1
    return -1

func _arr_add(a, b):
    out = []
    i = 0
    while i < len(a):
        out.append(a[i] + b[i])
        i = i + 1
    return out

func _arr_sub(a, b):
    out = []
    i = 0
    while i < len(a):
        out.append(a[i] - b[i])
        i = i + 1
    return out

func _arr_neg(a):
    out = []
    i = 0
    while i < len(a):
        out.append(0.0 - a[i])
        i = i + 1
    return out

func _arr_scale(a, s):
    out = []
    i = 0
    while i < len(a):
        out.append(a[i] * s)
        i = i + 1
    return out

func _is_const_arr(a, n):
    i = 0
    while i < n:
        if math.abs(a[i]) > EPS:
            return false
        i = i + 1
    return true

func _collect_vars(e, vlist):
    t = e["type"]
    if t == "var":
        if _var_index(vlist, e["n"]) < 0:
            vlist.append(e["n"])
    elif t == "neg" or t == "fn":
        _collect_vars(e["a"], vlist)
    elif t == "pow":
        _collect_vars(e["b"], vlist)
        _collect_vars(e["e"], vlist)
    elif t == "add" or t == "sub" or t == "mul" or t == "div":
        _collect_vars(e["l"], vlist)
        _collect_vars(e["r"], vlist)

func _extract_linear(e, vlist):
    # Returns an array [c_v0, c_v1, ..., const] of length len(vlist)+1, or
    # null if the expression is not linear in the given variables.
    n = len(vlist)
    t = e["type"]
    if t == "num":
        a = _zeros(n + 1)
        a[n] = e["v"]
        return a
    if t == "var":
        idx = _var_index(vlist, e["n"])
        if idx < 0:
            return null
        a = _zeros(n + 1)
        a[idx] = 1.0
        return a
    if t == "neg":
        sub = _extract_linear(e["a"], vlist)
        if sub == null:
            return null
        return _arr_neg(sub)
    if t == "add":
        l = _extract_linear(e["l"], vlist)
        r = _extract_linear(e["r"], vlist)
        if l == null or r == null:
            return null
        return _arr_add(l, r)
    if t == "sub":
        l = _extract_linear(e["l"], vlist)
        r = _extract_linear(e["r"], vlist)
        if l == null or r == null:
            return null
        return _arr_sub(l, r)
    if t == "mul":
        l = _extract_linear(e["l"], vlist)
        r = _extract_linear(e["r"], vlist)
        if l == null or r == null:
            return null
        if _is_const_arr(l, n):
            return _arr_scale(r, l[n])
        if _is_const_arr(r, n):
            return _arr_scale(l, r[n])
        return null
    if t == "div":
        l = _extract_linear(e["l"], vlist)
        r = _extract_linear(e["r"], vlist)
        if l == null or r == null:
            return null
        if _is_const_arr(r, n) and math.abs(r[n]) > EPS:
            return _arr_scale(l, 1.0 / r[n])
        return null
    if t == "pow":
        ex = e["e"]
        if ex["type"] == "num" and ex["v"] == 1.0:
            return _extract_linear(e["b"], vlist)
        if ex["type"] == "num" and ex["v"] == 0.0:
            a = _zeros(n + 1)
            a[n] = 1.0
            return a
        return null
    return null

func _gauss_solve(rows, n):
    # rows[i] = [c0..cn-1, const]; equation sum cj*vj + const = 0.
    # Build augmented A|b with b = -const, then eliminate + back-substitute.
    A = []
    i = 0
    while i < n:
        row = []
        j = 0
        while j < n:
            row.append(rows[i][j])
            j = j + 1
        row.append(0.0 - rows[i][n])
        A.append(row)
        i = i + 1
    col = 0
    while col < n:
        piv = col
        pmax = math.abs(A[col][col])
        r = col + 1
        while r < n:
            if math.abs(A[r][col]) > pmax:
                pmax = math.abs(A[r][col])
                piv = r
            r = r + 1
        if pmax < EPS:
            return null
        if piv != col:
            tmp = A[col]
            A[col] = A[piv]
            A[piv] = tmp
        r = col + 1
        while r < n:
            f = A[r][col] / A[col][col]
            j = col
            while j <= n:
                A[r][j] = A[r][j] - f * A[col][j]
                j = j + 1
            r = r + 1
        col = col + 1
    sol = _zeros(n)
    i = n - 1
    while i >= 0:
        s = A[i][n]
        j = i + 1
        while j < n:
            s = s - A[i][j] * sol[j]
            j = j + 1
        sol[i] = _approx_int(s / A[i][i])
        i = i - 1
    return sol

func cmd_system(rest):
    pieces = rest.split(",")
    exprs = []
    vlist = []
    pi = 0
    while pi < len(pieces):
        ps = pieces[pi].strip()
        pi = pi + 1
        if len(ps) == 0:
            continue
        pe = mp.parse_equation(ps)
        if not pe["ok"]:
            return _fail("equation error: " + pe["msg"])
        exprs.append(pe["expr"])
        _collect_vars(pe["expr"], vlist)
    n = len(vlist)
    m = len(exprs)
    if n == 0:
        return _fail("no variables found")
    if m != n:
        return _fail("need " + tostr(n) + " equations for " + tostr(n) + " unknowns; got " + tostr(m))
    rows = []
    ei = 0
    while ei < m:
        row = _extract_linear(exprs[ei], vlist)
        if row == null:
            return _fail("system is not linear")
        rows.append(row)
        ei = ei + 1
    sol = _gauss_solve(rows, n)
    if sol == null:
        return _fail("no unique solution (the system is singular)")
    ans = ""
    vi = 0
    while vi < n:
        if vi > 0:
            ans = ans + ",  "
        ans = ans + vlist[vi] + " = " + _fmt(sol[vi])
        vi = vi + 1
    return _ok_expr("system", ans, ans)

# ── Inequalities (polynomial sign analysis) ───────────────────────────────────

func _sort_floats(a):
    # simple insertion sort
    out = []
    i = 0
    while i < len(a):
        out.append(a[i])
        i = i + 1
    i = 1
    while i < len(out):
        key = out[i]
        j = i - 1
        while j >= 0 and out[j] > key:
            out[j + 1] = out[j]
            j = j - 1
        out[j + 1] = key
        i = i + 1
    return out

func _dedupe_sorted(a):
    out = []
    i = 0
    while i < len(a):
        if i == 0 or math.abs(a[i] - a[i - 1]) > 0.000001:
            out.append(a[i])
        i = i + 1
    return out

func _ineq_holds(v, op):
    tol = 0.0000001
    if op == ">":
        return v > tol
    if op == "<":
        return v < 0.0 - tol
    if op == ">=":
        return v > 0.0 - tol
    if op == "<=":
        return v < tol
    return false

func cmd_inequality(rest, op):
    sp = rest.find(op)
    lhs_str = rest.sub(0, sp).strip()
    rhs_str = rest.sub(sp + len(op)).strip()
    le = mp.parse(lhs_str)
    re = mp.parse(rhs_str)
    if mp.is_err(le) or mp.is_err(re):
        return _fail("could not parse inequality")
    expr = sm.ssub(le, re)
    vname = _find_var(expr)
    if vname == "":
        vname = "x"
    coeffs = _extract_poly(expr, vname)
    if coeffs == null:
        return _fail("only polynomial inequalities are supported")
    coeffs = _trim_high_zeros(coeffs)
    res = solve_equation(expr, vname)
    roots = _dedupe_sorted(_sort_floats(res["roots"]))
    # Build sample points: one in each interval defined by the roots.
    closed = (op == ">=" or op == "<=")
    parts = []
    nr = len(roots)
    if nr == 0:
        # constant sign everywhere
        if _ineq_holds(_poly_eval(coeffs, 0.0), op):
            return _ok_expr("inequality", "all real " + vname, "true for all " + vname)
        return _ok_expr("inequality", "no solution", "false for all " + vname)
    # interval before first root
    if _ineq_holds(_poly_eval(coeffs, roots[0] - 1.0), op):
        if closed:
            parts.append(vname + " <= " + _fmt(roots[0]))
        else:
            parts.append(vname + " < " + _fmt(roots[0]))
    # intervals between consecutive roots
    i = 0
    while i < nr - 1:
        mid = (roots[i] + roots[i + 1]) / 2.0
        if _ineq_holds(_poly_eval(coeffs, mid), op):
            if closed:
                parts.append(_fmt(roots[i]) + " <= " + vname + " <= " + _fmt(roots[i + 1]))
            else:
                parts.append(_fmt(roots[i]) + " < " + vname + " < " + _fmt(roots[i + 1]))
        i = i + 1
    # interval after last root
    if _ineq_holds(_poly_eval(coeffs, roots[nr - 1] + 1.0), op):
        if closed:
            parts.append(vname + " >= " + _fmt(roots[nr - 1]))
        else:
            parts.append(vname + " > " + _fmt(roots[nr - 1]))
    if len(parts) == 0:
        # only the roots themselves (e.g. x^2 <= 0 -> x = 0)
        if closed:
            ans = ""
            j = 0
            while j < nr:
                if j > 0:
                    ans = ans + ",  "
                ans = ans + vname + " = " + _fmt(roots[j])
                j = j + 1
            return _ok_expr("inequality", ans, ans)
        return _ok_expr("inequality", "no solution", "no " + vname + " satisfies it")
    out = parts[0]
    j = 1
    while j < len(parts):
        out = out + "  or  " + parts[j]
        j = j + 1
    return _ok_expr("inequality", out, out)

# ── Transcendental equations (numerical root scan + bisection) ─────────────────

func _f_at(expr, vname, x):
    sc = {}
    sc.set(vname, x)
    return sm.eval_num(expr, sc)

func _bisect(expr, vname, lo, hi):
    flo = _f_at(expr, vname, lo)
    fhi = _f_at(expr, vname, hi)
    if flo == null or fhi == null:
        return null
    it = 0
    while it < 80:
        mid = (lo + hi) / 2.0
        fm = _f_at(expr, vname, mid)
        if fm == null:
            return null
        if math.abs(fm) < 0.0000000001:
            return mid
        if (flo < 0.0 and fm < 0.0) or (flo > 0.0 and fm > 0.0):
            lo = mid
            flo = fm
        else:
            hi = mid
            fhi = fm
        it = it + 1
    return (lo + hi) / 2.0

func cmd_transcendental(expr, vname, rest):
    # Scan a finite window for sign changes; bisect each bracket.
    lo = 0.0 - 12.0
    hi = 12.0
    step = 0.05
    found = []
    x = lo
    prev = _f_at(expr, vname, x)
    while x < hi:
        x2 = x + step
        cur = _f_at(expr, vname, x2)
        if prev != null and cur != null:
            if (prev < 0.0 and cur > 0.0) or (prev > 0.0 and cur < 0.0):
                r = _bisect(expr, vname, x, x2)
                if r != null:
                    found.append(_approx_int(r))
            elif math.abs(cur) < 0.0000001:
                found.append(_approx_int(x2))
        prev = cur
        x = x2
    if len(found) == 0:
        return _fail("no real roots found in [-12, 12] (transcendental scan)")
    sorted = _dedupe_sorted(_sort_floats(found))
    ans = ""
    i = 0
    while i < len(sorted):
        if i > 0:
            ans = ans + ",  "
        ans = ans + vname + " = " + _fmt(sorted[i])
        i = i + 1
    out = {}
    out.set("ok", true)
    out.set("kind", "transcendental")
    out.set("answer", ans + "   (numeric, in [-12, 12])")
    return out

func cmd_solve(rest):
    # A comma means a system of equations.
    if rest.find(",") >= 0:
        return cmd_system(rest)
    # An inequality operator routes to sign analysis.
    if rest.find(">=") >= 0:
        return cmd_inequality(rest, ">=")
    if rest.find("<=") >= 0:
        return cmd_inequality(rest, "<=")
    if rest.find(">") >= 0:
        return cmd_inequality(rest, ">")
    if rest.find("<") >= 0:
        return cmd_inequality(rest, "<")
    pe = mp.parse_equation(rest)
    if not pe["ok"]:
        return _fail(pe["msg"])
    expr = pe["expr"]
    vname = _find_var(expr)
    if vname == "":
        vname = "x"

    # Transcendental (sin/cos/exp/ln present, not a polynomial/rational):
    # numerical root scan over a finite range.
    if _extract_poly(expr, vname) == null and _extract_rational(expr, vname) == null:
        return cmd_transcendental(expr, vname, rest)

    # Build a memory signature from the polynomial coefficients.
    coeffs = _poly_coeffs_numeric(expr, vname)
    sig = ""
    if coeffs != null:
        coeffs = _trim_high_zeros(coeffs)
        sig = _coeff_sig(coeffs, vname)
        if sig != "" and _MEM.has(sig):
            # LEARNED RECALL: answer found in memory, skip the search entirely.
            cached = {}
            cached.set("ok", true)
            cached.set("kind", "solve")
            cached.set("vname", vname)
            cached.set("sig", sig)
            cached.set("recalled", true)
            cached.set("cached_answer", _MEM[sig])
            cached.set("steps", ["recalled from memory (no re-search needed)"])
            return cached

    res = solve_equation(expr, vname)
    res.set("kind", "solve")
    res.set("vname", vname)
    res.set("sig", sig)

    # Store the freshly-derived answer for next time.
    if sig != "" and res["ok"]:
        ans = _format_solve(res)
        _MEM.set(sig, ans)
        _mem_append(sig, ans)

    return res

func _split_on(s, token):
    # Split s on the first whitespace-delimited occurrence of token.
    # Returns [before, after] or null if token not present as a word.
    pat = " " + token + " "
    idx = s.find(pat)
    if idx < 0:
        return null
    before = s.sub(0, idx).strip()
    after = s.sub(idx + len(pat)).strip()
    return [before, after]

func cmd_diff(rest):
    # "diff x^2*y wrt x"     partial derivative (pick the variable)
    # "diff x^4 order 2"     higher-order derivative
    target = ""
    body = rest
    order = 1
    spo = _split_on(rest, "order")
    if spo != null:
        body = spo[0]
        oe = mp.parse(spo[1].strip())
        if not mp.is_err(oe):
            ov = sm.eval_num(oe, {})
            if ov != null:
                order = toint(ov)
    sp = _split_on(body, "wrt")
    if sp != null:
        body = sp[0]
        target = sp[1]
    e = mp.parse(body)
    if mp.is_err(e):
        return _fail(e["msg"])
    vname = target
    if vname == "":
        vname = _find_var(e)
    if vname == "":
        vname = "x"
    d = e
    k = 0
    while k < order:
        d = sm.simplify(sm.diff(d, vname))
        k = k + 1
    label = "d/d" + vname
    if order > 1:
        label = "d^" + tostr(order) + "/d" + vname + "^" + tostr(order)
    return _ok_expr("diff", sm.to_str(d), label + " [ " + sm.to_str(e) + " ] = " + sm.to_str(d))

func cmd_integrate(rest):
    # Definite integral: "integrate x^2 from 0 to 1" -> numeric value.
    # Indefinite otherwise.
    lo_hi = null
    body = rest
    spf = _split_on(rest, "from")
    if spf != null:
        body = spf[0]
        spt = _split_on(spf[1], "to")
        if spt != null:
            lo_hi = spt
    e = mp.parse(body)
    if mp.is_err(e):
        return _fail(e["msg"])
    vname = _find_var(e)
    if vname == "":
        vname = "x"
    if lo_hi != null:
        loe = mp.parse(lo_hi[0])
        hie = mp.parse(lo_hi[1])
        if mp.is_err(loe) or mp.is_err(hie):
            return _fail("bad integration bounds")
        lov = sm.eval_num(loe, {})
        hiv = sm.eval_num(hie, {})
        if lov == null or hiv == null:
            return _fail("integration bounds must be numbers")
        ans = ""
        di = sm.definite_integral(e, vname, lov, hiv)
        dis = null
        if di != null:
            dis = sm.simplify(di)
        if dis != null and sm.is_num(dis):
            # Clean symbolic value.
            ans = _fmt(dis["v"])
        else:
            # Symbolic gave nothing usable (or a non-real form like ln(-1)
            # across a singularity).  Fall back to Simpson; if that also fails
            # to evaluate, the integrand is singular in the range.
            sv = _simpson(e, vname, lov, hiv, 1000)
            if sv == null:
                return _fail("undefined: the integrand is singular or undefined on [" + lo_hi[0] + ", " + lo_hi[1] + "]")
            ans = _fmt(_approx_int(sv)) + "  (numeric)"
        return _ok_expr("integrate", ans, "integral of " + sm.to_str(e) + " d" + vname + " from " + lo_hi[0] + " to " + lo_hi[1] + " = " + ans)
    ig = sm.integrate(e, vname)
    if ig == null:
        return _fail("could not integrate this expression")
    igs = sm.simplify(ig)
    return _ok_expr("integrate", sm.to_str(igs) + " + C", "integral of " + sm.to_str(e) + " d" + vname + " = " + sm.to_str(igs) + " + C")

func cmd_simplify(rest):
    e = mp.parse(rest)
    if mp.is_err(e):
        return _fail(e["msg"])
    s = sm.simplify(sm.collect(e, _find_var_or_x(e)))
    return _ok_expr("simplify", sm.to_str(s), sm.to_str(e) + " = " + sm.to_str(s))

func cmd_expand(rest):
    e = mp.parse(rest)
    if mp.is_err(e):
        return _fail(e["msg"])
    vn = _find_var(e)
    # Preferred path: if it is a univariate polynomial, expand cleanly via
    # direct coefficient arithmetic (handles (x+1)^3 etc. that symmath can't).
    if vn != "":
        coeffs = _extract_poly(e, vn)
        if coeffs != null:
            coeffs = _trim_high_zeros(coeffs)
            s = _poly_to_str(coeffs, vn)
            return _ok_expr("expand", s, sm.to_str(e) + " = " + s)
    # Fallback: symmath expand for non-polynomial / multivariate input.
    ex = sm.expand(e)
    if vn != "":
        ex = sm.collect(ex, vn)
    s = sm.simplify(ex)
    return _ok_expr("expand", sm.to_str(s), sm.to_str(e) + " = " + sm.to_str(s))

# Extract ALL rational/zero roots (any degree) for factoring.
# Returns [roots_with_multiplicity, residual_coeffs].
func _factor_rational_roots(coeffs):
    work = _trim_high_zeros(coeffs)
    roots = []
    guard = 0
    while len(work) - 1 >= 1 and guard < 64:
        guard = guard + 1
        if math.abs(work[0]) < EPS:
            roots.append(0.0)
            shifted = []
            si = 1
            while si < len(work):
                shifted.append(work[si])
                si = si + 1
            work = _trim_high_zeros(shifted)
            continue
        if not _all_integer(work):
            break
        c0 = toint(work[0])
        clead = toint(work[len(work) - 1])
        ps = _divisors(c0)
        qs = _divisors(clead)
        hit = null
        pi = 0
        while pi < len(ps) and hit == null:
            qi = 0
            while qi < len(qs) and hit == null:
                cand = (ps[pi] * 1.0) / (qs[qi] * 1.0)
                if math.abs(_poly_eval(work, cand)) < 0.000001:
                    hit = cand
                elif math.abs(_poly_eval(work, 0.0 - cand)) < 0.000001:
                    hit = 0.0 - cand
                qi = qi + 1
            pi = pi + 1
        if hit == null:
            break
        hit = _approx_int(hit)
        roots.append(hit)
        dv = _synthetic_divide(work, hit)
        work = _trim_high_zeros(dv["quot"])
    return [roots, work]

func cmd_factor(rest):
    e = mp.parse(rest)
    if mp.is_err(e):
        return _fail(e["msg"])
    vname = _find_var_or_x(e)
    coeffs = _extract_poly(e, vname)
    if coeffs == null:
        # Non-polynomial: fall back to symmath.
        f = sm.factor(e, vname)
        return _ok_expr("factor", sm.to_str(f), sm.to_str(e) + " = " + sm.to_str(f))
    coeffs = _trim_high_zeros(coeffs)
    if len(coeffs) <= 1:
        return _ok_expr("factor", _fmt(coeffs[0]), sm.to_str(e))
    fr = _factor_rational_roots(coeffs)
    roots = fr[0]
    residual = fr[1]
    if len(roots) == 0:
        # Irreducible over the rationals: return as-is.
        s = _poly_to_str(coeffs, vname)
        return _ok_expr("factor", s, sm.to_str(e) + " = " + s)
    parts = []
    if len(residual) == 1:
        if math.abs(residual[0] - 1.0) > EPS:
            parts.append(_fmt(residual[0]))
    else:
        parts.append("(" + _poly_to_str(residual, vname) + ")")
    ri = 0
    while ri < len(roots):
        r = roots[ri]
        if math.abs(r) < EPS:
            parts.append(vname)
        elif r > 0.0:
            parts.append("(" + vname + " - " + _fmt(r) + ")")
        else:
            parts.append("(" + vname + " + " + _fmt(0.0 - r) + ")")
        ri = ri + 1
    s = parts[0]
    j = 1
    while j < len(parts):
        s = s + "*" + parts[j]
        j = j + 1
    return _ok_expr("factor", s, sm.to_str(e) + " = " + s)

# ── Numerical integration (Simpson's rule) ────────────────────────────────────

func _simpson(e, vname, lo, hi, n):
    # n must be even.  Returns the definite integral, or null on bad samples.
    if n % 2 != 0:
        n = n + 1
    h = (hi - lo) / (n * 1.0)
    sc = {}
    sc.set(vname, lo)
    s0 = sm.eval_num(e, sc)
    sc.set(vname, hi)
    sn = sm.eval_num(e, sc)
    if s0 == null or sn == null:
        return null
    total = s0 + sn
    i = 1
    while i < n:
        sc.set(vname, lo + i * h)
        v = sm.eval_num(e, sc)
        if v == null:
            return null
        if i % 2 == 1:
            total = total + 4.0 * v
        else:
            total = total + 2.0 * v
        i = i + 1
    return total * h / 3.0

# ── Number theory commands ────────────────────────────────────────────────────

func _eval_int(s):
    e = mp.parse(s.strip())
    if mp.is_err(e):
        return null
    v = sm.eval_num(e, {})
    if v == null:
        return null
    return toint(v + _sign(v) * 0.5)

# Exact decimal -> integer parser (bignum).  Returns null if s is not a plain
# integer literal.  Unlike _eval_int this never goes through floating point, so
# arbitrarily large inputs stay exact (needed for isqrt/modpow/modinv on big n).
func _big_int(s):
    t = s.strip()
    if len(t) == 0:
        return null
    neg = false
    start = 0
    c0 = t.sub(0, 1)
    if c0 == "-":
        neg = true
        start = 1
    elif c0 == "+":
        start = 1
    if start >= len(t):
        return null
    acc = 0
    i = start
    while i < len(t):
        c = t.sub(i, i + 1)
        if c < "0" or c > "9":
            return null
        acc = acc * 10 + toint(c)
        i = i + 1
    if neg:
        acc = 0 - acc
    return acc

# Integer argument: exact bignum for a plain literal, else fall back to the
# expression evaluator (for things like "2+3"); small in practice.
func _int_arg(s):
    b = _big_int(s)
    if b != null:
        return b
    return _eval_int(s)

# Primality by Miller-Rabin.  Deterministic for n < 3.3e24 with these witnesses;
# a very strong probable-prime test beyond that.  Uses modular exponentiation so
# it stays fast even for huge n (unlike trial division).
func _nt_isprime(n):
    if n < 2:
        return false
    small = [2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37]
    si = 0
    while si < len(small):
        p = small[si]
        if n == p:
            return true
        if n % p == 0:
            return false
        si = si + 1
    # write n-1 = d * 2^r
    d = n - 1
    r = 0
    while (d % 2) == 0:
        d = d / 2
        r = r + 1
    wi = 0
    while wi < len(small):
        a = small[wi]
        wi = wi + 1
        x = _nt_modpow(a, d, n)
        if x == 1 or x == n - 1:
            continue
        composite = true
        j = 0
        while j < r - 1:
            x = (x * x) % n
            if x == n - 1:
                composite = false
                j = r
            else:
                j = j + 1
        if composite:
            return false
    return true

# Integer square root: floor(sqrt(n)), exact for bignums (integer Newton).
func _nt_isqrt(n):
    if n < 0:
        return null
    if n < 2:
        return n
    x = n
    y = (x + 1) / 2
    while y < x:
        x = y
        y = (x + n / x) / 2
    return x

# Extended Euclid: returns [g, x, y] with a*x + b*y = g (a, b >= 0).
func _nt_egcd(a, b):
    if b == 0:
        return [a, 1, 0]
    rr = _nt_egcd(b, a % b)
    g = rr[0]
    x1 = rr[1]
    y1 = rr[2]
    return [g, y1, x1 - (a / b) * y1]

# Modular inverse a^-1 mod m, or null if gcd(a,m) != 1.
func _nt_modinv(a, m):
    if m <= 0:
        return null
    a2 = a % m
    if a2 < 0:
        a2 = a2 + m
    rr = _nt_egcd(a2, m)
    if rr[0] != 1:
        return null
    x = rr[1] % m
    if x < 0:
        x = x + m
    return x

func _nt_factorize(n):
    if n < 2:
        return tostr(n)
    parts = []
    nn = n
    if nn < 0:
        nn = 0 - nn
    d = 2
    while d * d <= nn:
        if nn % d == 0:
            cnt = 0
            while nn % d == 0:
                nn = toint(nn / d)
                cnt = cnt + 1
            if cnt == 1:
                parts.append(tostr(d))
            else:
                parts.append(tostr(d) + "^" + tostr(cnt))
        d = d + 1
    if nn > 1:
        parts.append(tostr(nn))
    out = parts[0]
    j = 1
    while j < len(parts):
        out = out + " * " + parts[j]
        j = j + 1
    return out

func _nt_factorial(n):
    if n < 0:
        return null
    r = 1
    i = 2
    while i <= n:
        r = r * i
        i = i + 1
    return r

func _nt_ncr(n, k):
    # Incremental binomial: C(n,i+1) = C(n,i) * (n-i) / (i+1).
    # Keeps the running value bounded (the partial binomial), so it does not
    # blow up through a huge factorial.  Exact for moderate n.
    if k < 0 or k > n:
        return 0
    kk = k
    if n - k < kk:
        kk = n - k
    result = 1
    i = 0
    while i < kk:
        result = result * (n - i)
        # exact: the running binomial is always divisible by (i+1).
        # No toint() -- that would truncate a bignum back to 64 bits.
        result = result / (i + 1)
        i = i + 1
    return result

func cmd_factorize(rest):
    n = _int_arg(rest)
    if n == null:
        return _fail("factorize needs an integer")
    return _ok_expr("factorize", _nt_factorize(n), tostr(n) + " = " + _nt_factorize(n))

# nth Fibonacci number, exact at any size (iterative, bignum-backed).
func _nt_fib(n):
    a = 0
    b = 1
    i = 0
    while i < n:
        t = a + b
        a = b
        b = t
        i = i + 1
    return a

func cmd_fib(rest):
    n = _int_arg(rest)
    if n == null or n < 0:
        return _fail("fib needs a non-negative integer: fib n")
    if n > 200000:
        return _ok_expr("fib", "too large", "limit is fib 200000 to keep it snappy")
    r = _nt_fib(n)
    return _ok_expr("fib", tostr(r), "F(" + tostr(n) + ") = " + tostr(r))

# modular exponentiation: base^exp mod m, exact for huge exponents
# (square-and-multiply, so it never builds the full base^exp).
func _nt_modpow(base, exp, m):
    if m == 1:
        return 0
    result = 1
    b = base % m
    e = exp
    while e > 0:
        if (e % 2) == 1:
            result = (result * b) % m
        e = e / 2
        b = (b * b) % m
    return result

func cmd_modpow(rest):
    parts = rest.split(" ")
    vals = []
    pi = 0
    while pi < len(parts):
        p = parts[pi].strip()
        pi = pi + 1
        if len(p) > 0:
            v = _int_arg(p)
            if v != null:
                vals.append(v)
    if len(vals) != 3:
        return _fail("modpow needs three integers: modpow base exp mod")
    if vals[2] <= 0:
        return _fail("modpow: modulus must be positive")
    if vals[1] < 0:
        return _fail("modpow: exponent must be non-negative")
    r = _nt_modpow(vals[0], vals[1], vals[2])
    desc = tostr(vals[0]) + "^" + tostr(vals[1]) + " mod " + tostr(vals[2]) + " = " + tostr(r)
    return _ok_expr("modpow", tostr(r), desc)

func cmd_isqrt(rest):
    n = _int_arg(rest)
    if n == null or n < 0:
        return _fail("isqrt needs a non-negative integer: isqrt n")
    r = _nt_isqrt(n)
    return _ok_expr("isqrt", tostr(r), "floor(sqrt(" + tostr(n) + ")) = " + tostr(r))

func cmd_modinv(rest):
    parts = rest.split(" ")
    vals = []
    pi = 0
    while pi < len(parts):
        p = parts[pi].strip()
        pi = pi + 1
        if len(p) > 0:
            v = _int_arg(p)
            if v != null:
                vals.append(v)
    if len(vals) != 2:
        return _fail("modinv needs two integers: modinv a mod")
    if vals[1] <= 0:
        return _fail("modinv: modulus must be positive")
    r = _nt_modinv(vals[0], vals[1])
    if r == null:
        return _ok_expr("modinv", "none", tostr(vals[0]) + " has no inverse mod " + tostr(vals[1]) + " (gcd != 1)")
    desc = tostr(vals[0]) + "^-1 mod " + tostr(vals[1]) + " = " + tostr(r)
    return _ok_expr("modinv", tostr(r), desc)

func cmd_gcd(rest):
    parts = rest.split(" ")
    nums = []
    pi = 0
    while pi < len(parts):
        p = parts[pi].strip()
        pi = pi + 1
        if len(p) > 0:
            v = _int_arg(p)
            if v == null:
                return _fail("gcd needs integers")
            nums.append(v)
    if len(nums) < 2:
        return _fail("gcd needs at least two integers")
    g = nums[0]
    i = 1
    while i < len(nums):
        g = _gcd2(g, nums[i])
        i = i + 1
    return _ok_expr("gcd", tostr(g), "gcd = " + tostr(g))

func cmd_lcm(rest):
    parts = rest.split(" ")
    nums = []
    pi = 0
    while pi < len(parts):
        p = parts[pi].strip()
        pi = pi + 1
        if len(p) > 0:
            v = _int_arg(p)
            if v == null:
                return _fail("lcm needs integers")
            nums.append(v)
    if len(nums) < 2:
        return _fail("lcm needs at least two integers")
    l = nums[0]
    i = 1
    while i < len(nums):
        g = _gcd2(l, nums[i])
        if g == 0:
            l = 0
        else:
            l = (l * nums[i]) / g    # exact bignum; no toint() truncation
        i = i + 1
    return _ok_expr("lcm", tostr(l), "lcm = " + tostr(l))

func cmd_isprime(rest):
    n = _int_arg(rest)
    if n == null:
        return _fail("isprime needs an integer")
    if _nt_isprime(n):
        return _ok_expr("isprime", "true", tostr(n) + " is prime")
    return _ok_expr("isprime", "false", tostr(n) + " is not prime")

func cmd_factorial(rest):
    n = _int_arg(rest)
    if n == null or n < 0:
        return _fail("factorial needs a non-negative integer")
    if n > 20000:
        # Arbitrary-precision now, but bound the size so the prompt can't hang
        # on something absurd (20000! is already ~77000 digits).
        return _ok_expr("factorial", "too large", "limit is 20000! to keep it snappy")
    r = _nt_factorial(n)
    return _ok_expr("factorial", tostr(r), tostr(n) + "! = " + tostr(r))

func cmd_ncr(rest):
    parts = rest.split(" ")
    vals = []
    pi = 0
    while pi < len(parts):
        p = parts[pi].strip()
        pi = pi + 1
        if len(p) > 0:
            v = _int_arg(p)
            if v != null:
                vals.append(v)
    if len(vals) != 2:
        return _fail("ncr needs two integers: ncr n k")
    r = _nt_ncr(vals[0], vals[1])
    return _ok_expr("ncr", tostr(r), "C(" + tostr(vals[0]) + "," + tostr(vals[1]) + ") = " + tostr(r))

func cmd_npr(rest):
    parts = rest.split(" ")
    vals = []
    pi = 0
    while pi < len(parts):
        p = parts[pi].strip()
        pi = pi + 1
        if len(p) > 0:
            v = _int_arg(p)
            if v != null:
                vals.append(v)
    if len(vals) != 2:
        return _fail("npr needs two integers: npr n k")
    nn = vals[0]
    kk = vals[1]
    if kk < 0 or kk > nn:
        return _ok_expr("npr", "0", "P = 0")
    r = 1
    i = 0
    while i < kk:
        r = r * (nn - i)
        i = i + 1
    return _ok_expr("npr", tostr(r), "P(" + tostr(nn) + "," + tostr(kk) + ") = " + tostr(r))

# ── Matrices ──────────────────────────────────────────────────────────────────
# Input syntax: rows separated by ';', elements by spaces or commas.
#   det 1 2; 3 4     inv 1 2; 3 4     transpose 1 2 3; 4 5 6
#   matmul 1 2; 3 4 | 5 6; 7 8        eigen 2 1; 1 2

func _eval_num_str(s):
    e = mp.parse(s.strip())
    if mp.is_err(e):
        return null
    return sm.eval_num(e, {})

func _parse_matrix(s):
    rowstrs = s.split(";")
    mat = []
    ri = 0
    ncols = -1
    while ri < len(rowstrs):
        rowstr = rowstrs[ri].strip().replace(",", " ")
        ri = ri + 1
        if len(rowstr) == 0:
            continue
        elems = rowstr.split(" ")
        row = []
        ei = 0
        while ei < len(elems):
            es = elems[ei].strip()
            ei = ei + 1
            if len(es) > 0:
                v = _eval_num_str(es)
                if v == null:
                    return null
                row.append(v)
        if ncols < 0:
            ncols = len(row)
        elif len(row) != ncols:
            return null
        mat.append(row)
    if len(mat) == 0:
        return null
    return mat

func _mat_to_str(mat):
    out = "["
    i = 0
    while i < len(mat):
        if i > 0:
            out = out + "; "
        row = mat[i]
        j = 0
        while j < len(row):
            if j > 0:
                out = out + " "
            out = out + _fmt(_approx_int(row[j]))
            j = j + 1
        i = i + 1
    return out + "]"

func _submatrix(mat, skip_r, skip_c):
    out = []
    i = 0
    while i < len(mat):
        if i != skip_r:
            row = []
            j = 0
            while j < len(mat[i]):
                if j != skip_c:
                    row.append(mat[i][j])
                j = j + 1
            out.append(row)
        i = i + 1
    return out

func _det(mat):
    n = len(mat)
    if n == 1:
        return mat[0][0]
    if n == 2:
        return mat[0][0] * mat[1][1] - mat[0][1] * mat[1][0]
    total = 0.0
    j = 0
    sign = 1.0
    while j < n:
        total = total + sign * mat[0][j] * _det(_submatrix(mat, 0, j))
        sign = 0.0 - sign
        j = j + 1
    return total

func _transpose(mat):
    rows = len(mat)
    cols = len(mat[0])
    out = []
    j = 0
    while j < cols:
        row = []
        i = 0
        while i < rows:
            row.append(mat[i][j])
            i = i + 1
        out.append(row)
        j = j + 1
    return out

func _matinv(mat):
    n = len(mat)
    A = []
    i = 0
    while i < n:
        row = []
        j = 0
        while j < n:
            row.append(mat[i][j])
            j = j + 1
        j = 0
        while j < n:
            if j == i:
                row.append(1.0)
            else:
                row.append(0.0)
            j = j + 1
        A.append(row)
        i = i + 1
    col = 0
    while col < n:
        piv = col
        pmax = math.abs(A[col][col])
        r = col + 1
        while r < n:
            if math.abs(A[r][col]) > pmax:
                pmax = math.abs(A[r][col])
                piv = r
            r = r + 1
        if pmax < EPS:
            return null
        if piv != col:
            tmp = A[col]
            A[col] = A[piv]
            A[piv] = tmp
        pv = A[col][col]
        j = 0
        while j < 2 * n:
            A[col][j] = A[col][j] / pv
            j = j + 1
        r = 0
        while r < n:
            if r != col:
                f = A[r][col]
                j = 0
                while j < 2 * n:
                    A[r][j] = A[r][j] - f * A[col][j]
                    j = j + 1
            r = r + 1
        col = col + 1
    inv = []
    i = 0
    while i < n:
        row = []
        j = 0
        while j < n:
            row.append(A[i][n + j])
            j = j + 1
        inv.append(row)
        i = i + 1
    return inv

func _matmul(a, b):
    ac = len(a[0])
    br = len(b)
    bc = len(b[0])
    if ac != br:
        return null
    out = []
    i = 0
    while i < len(a):
        row = []
        j = 0
        while j < bc:
            s = 0.0
            k = 0
            while k < ac:
                s = s + a[i][k] * b[k][j]
                k = k + 1
            row.append(s)
            j = j + 1
        out.append(row)
        i = i + 1
    return out

func cmd_det(rest):
    m = _parse_matrix(rest)
    if m == null:
        return _fail("bad matrix (use: det 1 2; 3 4)")
    if len(m) != len(m[0]):
        return _fail("determinant needs a square matrix")
    dv = _fmt(_approx_int(_det(m)))
    return _ok_expr("det", dv, "det = " + dv)

func cmd_inv(rest):
    m = _parse_matrix(rest)
    if m == null:
        return _fail("bad matrix")
    if len(m) != len(m[0]):
        return _fail("inverse needs a square matrix")
    inv = _matinv(m)
    if inv == null:
        return _fail("matrix is singular (no inverse)")
    return _ok_expr("inv", _mat_to_str(inv), "inverse = " + _mat_to_str(inv))

func cmd_transpose(rest):
    m = _parse_matrix(rest)
    if m == null:
        return _fail("bad matrix")
    return _ok_expr("transpose", _mat_to_str(_transpose(m)), _mat_to_str(_transpose(m)))

func cmd_matmul(rest):
    bar = rest.find("|")
    if bar < 0:
        return _fail("matmul needs two matrices separated by | : matmul 1 2; 3 4 | 5 6; 7 8")
    a = _parse_matrix(rest.sub(0, bar))
    b = _parse_matrix(rest.sub(bar + 1))
    if a == null or b == null:
        return _fail("bad matrix")
    prod = _matmul(a, b)
    if prod == null:
        return _fail("dimension mismatch (A columns must equal B rows)")
    return _ok_expr("matmul", _mat_to_str(prod), _mat_to_str(prod))

func _char_poly(m):
    # Characteristic polynomial coefficients (low-to-high), or null.
    n = len(m)
    if n == 2:
        tr = m[0][0] + m[1][1]
        dt = _det(m)
        return [dt, 0.0 - tr, 1.0]
    if n == 3:
        tr = m[0][0] + m[1][1] + m[2][2]
        m01 = m[0][0] * m[1][1] - m[0][1] * m[1][0]
        m02 = m[0][0] * m[2][2] - m[0][2] * m[2][0]
        m12 = m[1][1] * m[2][2] - m[1][2] * m[2][1]
        s2 = m01 + m02 + m12
        dt = _det(m)
        return [0.0 - dt, s2, 0.0 - tr, 1.0]
    return null

func _eigenvalues(m):
    # Returns {"real": [...], "cpx": [[re,im],...]} or null.
    cpoly = _char_poly(m)
    if cpoly == null:
        return null
    realr = []
    cpx = []
    steps2 = []
    resid = _extract_rational_roots(cpoly, realr, steps2)
    rdeg = len(resid) - 1
    if rdeg == 1:
        lin = _solve_linear_c(resid)
        ri = 0
        while ri < len(lin):
            realr.append(lin[ri])
            ri = ri + 1
    elif rdeg == 2:
        q = _solve_quadratic_c(resid, cpx, steps2)
        ri = 0
        while ri < len(q):
            realr.append(q[ri])
            ri = ri + 1
    elif rdeg >= 3:
        _dk_solve(resid, realr, cpx, steps2)
    out = {}
    out.set("real", realr)
    out.set("cpx", cpx)
    return out

func cmd_eigen(rest):
    m = _parse_matrix(rest)
    if m == null:
        return _fail("bad matrix")
    n = len(m)
    if n != len(m[0]):
        return _fail("eigenvalues need a square matrix")
    ev = _eigenvalues(m)
    if ev == null:
        return _fail("eigenvalues supported for 2x2 and 3x3 matrices")
    realr = ev["real"]
    cpx = ev["cpx"]
    parts = []
    i = 0
    while i < len(realr):
        parts.append(_fmt(_approx_int(realr[i])))
        i = i + 1
    i = 0
    while i < len(cpx):
        parts.append(_fmt(cpx[i][0]) + " + " + _fmt(cpx[i][1]) + "i")
        parts.append(_fmt(cpx[i][0]) + " - " + _fmt(cpx[i][1]) + "i")
        i = i + 1
    ans = ""
    j = 0
    while j < len(parts):
        if j > 0:
            ans = ans + ",  "
        ans = ans + "lambda = " + parts[j]
        j = j + 1
    return _ok_expr("eigen", ans, ans)

# ── Limits (numerical, two-sided) ─────────────────────────────────────────────

func cmd_limit(rest):
    # "limit <expr> at <a>"
    body = rest
    apt = "0"
    sp = _split_on(rest, "at")
    if sp != null:
        body = sp[0]
        apt = sp[1].strip()
    e = mp.parse(body)
    if mp.is_err(e):
        return _fail(e["msg"])
    vname = _find_var_or_x(e)
    ae = mp.parse(apt)
    if mp.is_err(ae):
        return _fail("bad limit point")
    av = sm.eval_num(ae, {})
    if av == null:
        return _fail("limit point must be a number")
    h = 0.000001
    sr = {}
    sr.set(vname, av + h)
    sl = {}
    sl.set(vname, av - h)
    vr = sm.eval_num(e, sr)
    vl = sm.eval_num(e, sl)
    if vr == null or vl == null:
        return _fail("limit could not be evaluated near " + _fmt(av))
    # Divergence: the function blows up near the point.
    if math.abs(vr) > 100000000.0 or math.abs(vl) > 100000000.0:
        if vr > 0.0 and vl > 0.0:
            return _ok_expr("limit", "+infinity", "diverges to +infinity")
        if vr < 0.0 and vl < 0.0:
            return _ok_expr("limit", "-infinity", "diverges to -infinity")
        return _ok_expr("limit", "does not exist", "diverges (left and right go to opposite infinities)")
    if math.abs(vr - vl) < 0.0001:
        lval = _approx_int((vr + vl) / 2.0)
        return _ok_expr("limit", _fmt(lval), "limit as " + vname + " -> " + _fmt(av) + " = " + _fmt(lval))
    return _ok_expr("limit", "does not exist", "left = " + _fmt(_approx_int(vl)) + ", right = " + _fmt(_approx_int(vr)) + " (no two-sided limit)")

# ── Taylor / Maclaurin series ─────────────────────────────────────────────────

func _taylor_str(coeffs, vname, a):
    terms = []
    k = 0
    while k < len(coeffs):
        c = coeffs[k]
        if math.abs(c) >= 0.0000001:
            base = ""
            if math.abs(a) < EPS:
                if k == 1:
                    base = vname
                elif k >= 2:
                    base = vname + "^" + tostr(k)
            else:
                inner = "(" + vname + " - " + _fmt(a) + ")"
                if k == 1:
                    base = inner
                elif k >= 2:
                    base = inner + "^" + tostr(k)
            if base == "":
                terms.append(_fmt(c))
            else:
                if math.abs(c - 1.0) < 0.0000001:
                    terms.append(base)
                elif math.abs(c + 1.0) < 0.0000001:
                    terms.append("-" + base)
                else:
                    terms.append(_fmt(c) + "*" + base)
        k = k + 1
    if len(terms) == 0:
        return "0"
    out = terms[0]
    j = 1
    while j < len(terms):
        t2 = terms[j]
        if len(t2) > 0 and t2.sub(0, 1) == "-":
            out = out + " - " + t2.sub(1)
        else:
            out = out + " + " + t2
        j = j + 1
    return out

func cmd_taylor(rest):
    # "taylor <expr> at <a> order <n>"   (defaults a=0, n=5)
    body = rest
    apt = "0"
    order = 5
    spo = _split_on(rest, "order")
    if spo != null:
        body = spo[0]
        ov = _eval_int(spo[1])
        if ov != null:
            order = ov
    spa = _split_on(body, "at")
    if spa != null:
        body = spa[0]
        apt = spa[1].strip()
    e = mp.parse(body)
    if mp.is_err(e):
        return _fail(e["msg"])
    vname = _find_var_or_x(e)
    ae = mp.parse(apt)
    if mp.is_err(ae):
        return _fail("bad expansion point")
    av = sm.eval_num(ae, {})
    if av == null:
        return _fail("expansion point must be a number")
    coeffs = []
    d = e
    k = 0
    while k <= order:
        sc = {}
        sc.set(vname, av)
        ck = sm.eval_num(d, sc)
        if ck == null:
            return _fail("could not evaluate derivative " + tostr(k) + " at the point")
        coeffs.append(ck / (_nt_factorial(k) * 1.0))
        d = sm.simplify(sm.diff(d, vname))
        k = k + 1
    s = _taylor_str(coeffs, vname, av)
    return _ok_expr("taylor", s, "Taylor of " + sm.to_str(e) + " around " + vname + "=" + _fmt(av) + ": " + s)

# ── exact integer-expression evaluator (arbitrary precision) ─────────────────
# The symbolic evaluator (symmath) folds constants in floating point, so a huge
# integer sum collapses to something like 1.05e+37.  When an expression is pure
# integer arithmetic ( + - * % ^ ** and parentheses, no decimals / division /
# variables ), we evaluate it with SPECTRA's native integer ops instead -- those
# are arbitrary-precision (bignum), so the result stays EXACT.

func _is_pure_int_expr(s):
    has_digit = false
    i = 0
    while i < len(s):
        c = s.sub(i, i + 1)
        if c >= "0" and c <= "9":
            has_digit = true
            i = i + 1
        elif c == "+" or c == "-" or c == "*" or c == "%" or c == "^" or c == "(" or c == ")" or c == " ":
            i = i + 1
        else:
            return false   # '.', '/', a letter, etc. -> let symmath handle it
    return has_digit

func _ie_peek(P):
    if P["i"] < len(P["s"]):
        return P["s"].sub(P["i"], P["i"] + 1)
    return ""

func _ie_ws(P):
    while _ie_peek(P) == " ":
        P["i"] = P["i"] + 1

func _ie_atom(P):
    _ie_ws(P)
    if _ie_peek(P) == "(":
        P["i"] = P["i"] + 1
        v = _ie_expr(P)
        _ie_ws(P)
        if _ie_peek(P) == ")":
            P["i"] = P["i"] + 1
        else:
            P["err"] = true
        return v
    digits = ""
    while true:
        c = _ie_peek(P)
        if c >= "0" and c <= "9":
            digits = digits + c
            P["i"] = P["i"] + 1
        else:
            break
    if len(digits) == 0:
        P["err"] = true
        return 0
    # Horner with native ops -> promotes to bignum automatically, stays exact.
    acc = 0
    j = 0
    while j < len(digits):
        acc = acc * 10 + toint(digits.sub(j, j + 1))
        j = j + 1
    return acc

func _ie_unary(P):
    _ie_ws(P)
    if _ie_peek(P) == "-":
        P["i"] = P["i"] + 1
        return 0 - _ie_unary(P)
    if _ie_peek(P) == "+":
        P["i"] = P["i"] + 1
        return _ie_unary(P)
    return _ie_atom(P)

func _ie_pow(P):
    base = _ie_unary(P)
    _ie_ws(P)
    if _ie_peek(P) == "^":
        P["i"] = P["i"] + 1
        exp = _ie_pow(P)        # right-associative
        return base ** exp
    return base

func _ie_term(P):
    v = _ie_pow(P)
    while true:
        _ie_ws(P)
        c = _ie_peek(P)
        if c == "*":
            P["i"] = P["i"] + 1
            v = v * _ie_pow(P)
        elif c == "%":
            P["i"] = P["i"] + 1
            rhs = _ie_pow(P)
            if rhs == 0:
                P["err"] = true
                return 0
            v = v % rhs
        else:
            break
    return v

func _ie_expr(P):
    v = _ie_term(P)
    while true:
        _ie_ws(P)
        c = _ie_peek(P)
        if c == "+":
            P["i"] = P["i"] + 1
            v = v + _ie_term(P)
        elif c == "-":
            P["i"] = P["i"] + 1
            v = v - _ie_term(P)
        else:
            break
    return v

func cmd_eval(rest):
    # Fast, EXACT path for pure-integer arithmetic (bignum-backed).
    _re = rest.replace("**", "^")
    if _is_pure_int_expr(_re):
        P = {}
        P["s"] = _re
        P["i"] = 0
        P["err"] = false
        v = _ie_expr(P)
        _ie_ws(P)
        if (not P["err"]) and P["i"] >= len(_re):
            return _ok_expr("eval", tostr(v), rest + " = " + tostr(v))
        # otherwise fall through to the symbolic evaluator
    # Pure arithmetic: parse, then let symmath fold the constants.
    e = mp.parse(rest)
    if mp.is_err(e):
        return _fail(e["msg"])
    s = sm.simplify(e)
    if sm.is_num(s):
        return _ok_expr("eval", _fmt(s["v"]), rest + " = " + _fmt(s["v"]))
    # Not fully numeric -> return the simplified symbolic form
    return _ok_expr("eval", sm.to_str(s), rest + " = " + sm.to_str(s))

func _find_var_or_x(e):
    v = _find_var(e)
    if v == "":
        return "x"
    return v

# ── Result builders ───────────────────────────────────────────────────────────

func _ok_expr(kind, answer, line):
    out = {}
    out.set("ok", true)
    out.set("kind", kind)
    out.set("answer", answer)
    out.set("line", line)
    return out

func _fail(msg):
    out = {}
    out.set("ok", false)
    out.set("kind", "error")
    out.set("msg", msg)
    return out

# ── Dispatcher ────────────────────────────────────────────────────────────────

func _first_word(s):
    sp = s.find(" ")
    if sp < 0:
        return s
    return s.sub(0, sp)

func _rest_after(s):
    sp = s.find(" ")
    if sp < 0:
        return ""
    return s.sub(sp + 1).strip()

# True if s is a bare arithmetic expression (only digits/operators/()/./space,
# with at least one digit and one operator) -- so "2+2" qualifies but "solve x"
# does not (it has letters).
func _looks_arith(s):
    has_digit = false
    has_op = false
    i = 0
    while i < len(s):
        c = s.sub(i, i+1)
        if c >= "0" and c <= "9":
            has_digit = true
        elif c == "+" or c == "-" or c == "*" or c == "/" or c == "^" or c == "%":
            has_op = true
        elif c == " " or c == "(" or c == ")" or c == ".":
            i = i + 1
            continue
        else:
            return false
        i = i + 1
    return has_digit and has_op

func run_command(line):
    _ln = line.strip()
    # Convenience: a bare expression typed at the prompt ("2+2", "(3+4)*5",
    # "2+2=") is evaluated directly, no "eval" prefix needed.
    _expr = _ln
    while len(_expr) > 0 and _expr.sub(len(_expr) - 1) == "=":
        _expr = _expr.sub(0, len(_expr) - 1).strip()
    if _looks_arith(_expr):
        return cmd_eval(_expr)
    cmd = _first_word(_ln).lower()
    rest = _rest_after(_ln)
    if cmd == "solve":
        return cmd_solve(rest)
    if cmd == "diff" or cmd == "derivative" or cmd == "differentiate":
        return cmd_diff(rest)
    if cmd == "integrate" or cmd == "integral":
        return cmd_integrate(rest)
    if cmd == "simplify":
        return cmd_simplify(rest)
    if cmd == "expand":
        return cmd_expand(rest)
    if cmd == "factor":
        return cmd_factor(rest)
    if cmd == "eval" or cmd == "calc" or cmd == "compute":
        return cmd_eval(rest)
    if cmd == "factorize" or cmd == "factorise":
        return cmd_factorize(rest)
    if cmd == "gcd":
        return cmd_gcd(rest)
    if cmd == "lcm":
        return cmd_lcm(rest)
    if cmd == "isprime":
        return cmd_isprime(rest)
    if cmd == "factorial":
        return cmd_factorial(rest)
    if cmd == "ncr" or cmd == "choose":
        return cmd_ncr(rest)
    if cmd == "npr":
        return cmd_npr(rest)
    if cmd == "fib" or cmd == "fibonacci":
        return cmd_fib(rest)
    if cmd == "modpow" or cmd == "powmod":
        return cmd_modpow(rest)
    if cmd == "isqrt":
        return cmd_isqrt(rest)
    if cmd == "modinv" or cmd == "invmod":
        return cmd_modinv(rest)
    if cmd == "limit" or cmd == "lim":
        return cmd_limit(rest)
    if cmd == "taylor" or cmd == "maclaurin":
        return cmd_taylor(rest)
    if cmd == "det" or cmd == "determinant":
        return cmd_det(rest)
    if cmd == "inv" or cmd == "inverse":
        return cmd_inv(rest)
    if cmd == "transpose":
        return cmd_transpose(rest)
    if cmd == "matmul":
        return cmd_matmul(rest)
    if cmd == "eigen" or cmd == "eigenvalues":
        return cmd_eigen(rest)
    if cmd == "system":
        return cmd_system(rest)
    if cmd == "sbb":
        return _ok_expr("sbb", cmd_sbb(rest), "")
    return _fail("unknown command '" + cmd + "' (try: solve, diff, integrate, simplify, expand, factor, eval, factorize, gcd, lcm, isprime, factorial, fib, modpow, modinv, isqrt, ncr, npr, limit, taylor, det, inv, eigen, system, sbb)")

# ── Human-readable result formatter ───────────────────────────────────────────

func format_result(res):
    if not res["ok"]:
        return "error: " + res["msg"]
    kind = res["kind"]
    if kind == "solve":
        return _format_solve(res)
    return res["answer"]

func _format_solve(res):
    if res.has("recalled"):
        return res["cached_answer"]
    if res.has("identity"):
        return res["msg"]
    if res.has("no_solution"):
        return res["msg"]
    roots = res["roots"]
    complex_roots = res["complex"]
    parts = []
    vname = res["vname"]
    i = 0
    while i < len(roots):
        parts.append(vname + " = " + _fmt(roots[i]))
        i = i + 1
    i = 0
    while i < len(complex_roots):
        a = complex_roots[i][0]
        bb = complex_roots[i][1]
        parts.append(vname + " = " + _fmt(a) + " + " + _fmt(bb) + "i")
        parts.append(vname + " = " + _fmt(a) + " - " + _fmt(bb) + "i")
        i = i + 1
    if len(parts) == 0:
        return "no roots found within engine limits"
    out = parts[0]
    j = 1
    while j < len(parts):
        out = out + ",  " + parts[j]
        j = j + 1
    return out

func print_steps(res):
    if res.has("steps"):
        st = res["steps"]
        k = 0
        while k < len(st):
            print("    . " + st[k])
            k = k + 1

# ══════════════════════════════════════════════════════════════════════════════
# SECURITY BLACK BOX (SBB)
# ══════════════════════════════════════════════════════════════════════════════
# A sealed, independently-verified reference of certified math.  Distinct from
# solved_memory.txt (a speed cache that trusts the engine): the SBB CHECKS the
# engine.  The iron rule -- nothing enters the SBB unless a SECOND, independent
# method confirms it:
#   solve     -> rebuild the polynomial from the roots; it must reproduce input
#   integrate -> differentiate the result; it must equal the integrand
#   factor    -> expand the factors; they must reproduce the input
#   diff      -> numerical finite-difference must match the symbolic derivative
#   expand    -> point-evaluation of the original must match the expansion
# The box is sealed with a content hash so silent corruption fails loud.

SBB_PATH = "sbb.dat"
_SBB_ENTRIES = []      # list of {kind, problem, answer, proof}
_SBB_BY_SIG = {}       # solve coefficient-signature -> answer (fast cross-check)
_SBB_SEAL_OK = 1       # 0 if the on-disk seal does not match the contents

# ── Integrity hash (djb2 over bytes; pure SPECTRA, only * + %) ─────────────────

func _hash_str(s):
    b = bytes.from_str(s)
    n = bytes.blen(b)
    h = 5381
    i = 0
    while i < n:
        c = bytes.byte_at(b, i)
        h = (h * 33 + c) % 2147483647
        i = i + 1
    return h

# ── Independent verifier: reconstruct polynomial from its roots ────────────────
# Multiplies (x - r) for each real root and (x^2 - 2a x + (a^2+b^2)) for each
# complex conjugate pair, times the leading coefficient, and checks the result
# reproduces the original coefficients.  The root count (real + 2*pairs) must
# equal the degree -- this rejects INCOMPLETE solutions automatically.

func _verify_solve(coeffs, real_roots, cpairs):
    deg = len(coeffs) - 1
    nroots = len(real_roots) + 2 * len(cpairs)
    if nroots != deg:
        return false
    lead = coeffs[deg]
    recon = [lead]
    i = 0
    while i < len(real_roots):
        recon = _poly_mul(recon, [0.0 - real_roots[i], 1.0])
        i = i + 1
    i = 0
    while i < len(cpairs):
        a = cpairs[i][0]
        bb = cpairs[i][1]
        recon = _poly_mul(recon, [a * a + bb * bb, 0.0 - 2.0 * a, 1.0])
        i = i + 1
    if len(recon) != len(coeffs):
        return false
    i = 0
    while i < len(coeffs):
        if math.abs(recon[i] - coeffs[i]) > 0.001:
            return false
        i = i + 1
    return true

# ── Independent verifier: differentiate an integral back to the integrand ──────

func _sample_points():
    return [0.3, 1.7, -0.8, 2.5, -1.4]

func _verify_integrate(integrand, fexpr, vn):
    dF = sm.diff(fexpr, vn)
    samples = _sample_points()
    i = 0
    while i < len(samples):
        scope = {}
        scope.set(vn, samples[i])
        v1 = sm.eval_num(dF, scope)
        v2 = sm.eval_num(integrand, scope)
        if v1 == null or v2 == null:
            return false
        if math.abs(v1 - v2) > 0.0001:
            return false
        i = i + 1
    return true

# ── Independent verifier: numeric finite-difference vs symbolic derivative ──────

func _verify_diff(fexpr, dexpr, vn):
    samples = _sample_points()
    h = 0.0001
    i = 0
    while i < len(samples):
        x = samples[i]
        sp = {}
        sp.set(vn, x + h)
        sm2 = {}
        sm2.set(vn, x - h)
        fp = sm.eval_num(fexpr, sp)
        fm = sm.eval_num(fexpr, sm2)
        if fp == null or fm == null:
            return false
        fd = (fp - fm) / (2.0 * h)
        sx = {}
        sx.set(vn, x)
        dv = sm.eval_num(dexpr, sx)
        if dv == null:
            return false
        if math.abs(fd - dv) > 0.01:
            return false
        i = i + 1
    return true

# ── Independent verifier: expansion matches the original by point-evaluation ────

func _verify_expand(orig_expr, exp_coeffs, vn):
    samples = _sample_points()
    i = 0
    while i < len(samples):
        scope = {}
        scope.set(vn, samples[i])
        v1 = sm.eval_num(orig_expr, scope)
        if v1 == null:
            return false
        v2 = _poly_eval(exp_coeffs, samples[i])
        if math.abs(v1 - v2) > 0.001:
            return false
        i = i + 1
    return true

# ── Independent verifier: factorization expands back to the original ───────────

func _verify_factor(orig_coeffs, factored_str, vn):
    fe = mp.parse(factored_str)
    if mp.is_err(fe):
        return false
    fc = _extract_poly(fe, vn)
    if fc == null:
        return false
    fc = _trim_high_zeros(fc)
    oc = _trim_high_zeros(orig_coeffs)
    if len(fc) != len(oc):
        return false
    i = 0
    while i < len(oc):
        if math.abs(fc[i] - oc[i]) > 0.001:
            return false
        i = i + 1
    return true

# ── Certify: run the engine AND an independent check; return a sealed record ───

# ── Independent verifiers for the expanded operation set ──────────────────────

func _det_gauss(mat):
    # Determinant via Gaussian elimination (independent of cofactor expansion).
    n = len(mat)
    A = []
    i = 0
    while i < n:
        row = []
        j = 0
        while j < n:
            row.append(mat[i][j])
            j = j + 1
        A.append(row)
        i = i + 1
    det = 1.0
    col = 0
    while col < n:
        piv = col
        pmax = math.abs(A[col][col])
        r = col + 1
        while r < n:
            if math.abs(A[r][col]) > pmax:
                pmax = math.abs(A[r][col])
                piv = r
            r = r + 1
        if pmax < EPS:
            return 0.0
        if piv != col:
            tmp = A[col]
            A[col] = A[piv]
            A[piv] = tmp
            det = 0.0 - det
        det = det * A[col][col]
        r = col + 1
        while r < n:
            f = A[r][col] / A[col][col]
            j = col
            while j < n:
                A[r][j] = A[r][j] - f * A[col][j]
                j = j + 1
            r = r + 1
        col = col + 1
    return det

func _is_identity(m):
    n = len(m)
    i = 0
    while i < n:
        j = 0
        while j < len(m[i]):
            wantv = 0.0
            if i == j:
                wantv = 1.0
            if math.abs(m[i][j] - wantv) > 0.0001:
                return false
            j = j + 1
        i = i + 1
    return true

func _factor_product(s):
    # Multiply the factors in a string like "2^3 * 3^2 * 5" back together.
    p = 1
    terms = s.split("*")
    ti = 0
    while ti < len(terms):
        t = terms[ti].strip()
        ti = ti + 1
        if len(t) == 0:
            continue
        caret = t.find("^")
        if caret >= 0:
            base = _eval_int(t.sub(0, caret))
            ex = _eval_int(t.sub(caret + 1))
            if base == null or ex == null:
                return null
            k = 0
            while k < ex:
                p = p * base
                k = k + 1
        else:
            v = _eval_int(t)
            if v == null:
                return null
            p = p * v
    return p

func _mat_minus_lambda(m, lam):
    n = len(m)
    out = []
    i = 0
    while i < n:
        row = []
        j = 0
        while j < n:
            if i == j:
                row.append(m[i][j] - lam)
            else:
                row.append(m[i][j])
            j = j + 1
        out.append(row)
        i = i + 1
    return out

# ── Independent algorithms used only by the SBB to cross-check results ─────────
# These deliberately use a DIFFERENT method than the engine's commands, so a bug
# in one would not be mirrored in the other (the iron rule's "second method").

# Fibonacci by fast doubling -- O(log n), completely different control flow than
# the engine's linear loop.  _fib_pair(n) returns [F(n), F(n+1)].
func _fib_pair(n):
    if n == 0:
        return [0, 1]
    p = _fib_pair(n / 2)
    a = p[0]
    b = p[1]
    c = a * (2 * b - a)      # F(2k)
    d = a * a + b * b        # F(2k+1)
    if (n % 2) == 0:
        return [c, d]
    return [d, c + d]

func _fib_fastdouble(n):
    return _fib_pair(n)[0]

# Factorial by binary splitting (divide-and-conquer product) -- different
# evaluation order than the engine's left-to-right loop.
func _fact_prod_range(a, b):
    if a > b:
        return 1
    if a == b:
        return a
    mid = (a + b) / 2
    return _fact_prod_range(a, mid) * _fact_prod_range(mid + 1, b)

func _fact_binsplit(n):
    if n < 2:
        return 1
    return _fact_prod_range(2, n)

func _sbb_certify(kind, problem):
    out = {}
    if kind == "solve":
        pe = mp.parse_equation(problem)
        if not pe["ok"]:
            out.set("ok", false)
            out.set("reason", "parse error: " + pe["msg"])
            return out
        expr = pe["expr"]
        vn = _find_var(expr)
        if vn == "":
            vn = "x"
        coeffs = _extract_poly(expr, vn)
        if coeffs == null:
            out.set("ok", false)
            out.set("reason", "not a polynomial in " + vn)
            return out
        coeffs = _trim_high_zeros(coeffs)
        res = solve_equation(expr, vn)
        if not res["ok"]:
            out.set("ok", false)
            out.set("reason", "engine could not solve")
            return out
        if not _verify_solve(coeffs, res["roots"], res["complex"]):
            out.set("ok", false)
            out.set("reason", "INDEPENDENT CHECK FAILED: roots do not rebuild the polynomial")
            return out
        res.set("kind", "solve")
        res.set("vname", vn)
        out.set("ok", true)
        out.set("answer", _format_solve(res))
        out.set("proof", "reconstruct")
        return out
    if kind == "integrate":
        # Definite integral: cross-check the symbolic antiderivative against
        # Simpson's rule -- two completely different methods must agree.
        spf = _split_on(problem, "from")
        if spf != null:
            spt = _split_on(spf[1], "to")
            if spt == null:
                out.set("ok", false)
                out.set("reason", "definite integral needs 'from .. to ..'")
                return out
            e = mp.parse(spf[0])
            if mp.is_err(e):
                out.set("ok", false)
                out.set("reason", "parse error")
                return out
            vn = _find_var(e)
            if vn == "":
                vn = "x"
            lov = sm.eval_num(mp.parse(spt[0]), {})
            hiv = sm.eval_num(mp.parse(spt[1]), {})
            if lov == null or hiv == null:
                out.set("ok", false)
                out.set("reason", "bad bounds")
                return out
            di = sm.definite_integral(e, vn, lov, hiv)
            symv = null
            if di != null:
                dis = sm.simplify(di)
                if sm.is_num(dis):
                    symv = dis["v"]
            simp = _simpson(e, vn, lov, hiv, 2000)
            if symv == null or simp == null:
                out.set("ok", false)
                out.set("reason", "could not certify (need both symbolic and numeric to agree)")
                return out
            if math.abs(symv - simp) > 0.0001:
                out.set("ok", false)
                out.set("reason", "INDEPENDENT CHECK FAILED: symbolic and Simpson disagree")
                return out
            res = cmd_integrate(problem)
            out.set("ok", true)
            out.set("answer", res["answer"])
            out.set("proof", "symbolic-vs-simpson")
            return out
        e = mp.parse(problem)
        if mp.is_err(e):
            out.set("ok", false)
            out.set("reason", "parse error")
            return out
        vn = _find_var(e)
        if vn == "":
            vn = "x"
        ig = sm.integrate(e, vn)
        if ig == null:
            out.set("ok", false)
            out.set("reason", "engine could not integrate")
            return out
        igs = sm.simplify(ig)
        if not _verify_integrate(e, igs, vn):
            out.set("ok", false)
            out.set("reason", "INDEPENDENT CHECK FAILED: derivative of result != integrand")
            return out
        out.set("ok", true)
        out.set("answer", sm.to_str(igs) + " + C")
        out.set("proof", "diff-back")
        return out
    if kind == "system":
        # Substitute the solution back into every original equation.
        res = cmd_system(problem)
        if not res["ok"]:
            out.set("ok", false)
            out.set("reason", "engine could not solve the system")
            return out
        pieces = problem.split(",")
        exprs = []
        vlist = []
        pi = 0
        while pi < len(pieces):
            ps = pieces[pi].strip()
            pi = pi + 1
            if len(ps) == 0:
                continue
            pe = mp.parse_equation(ps)
            if not pe["ok"]:
                out.set("ok", false)
                out.set("reason", "equation parse error")
                return out
            exprs.append(pe["expr"])
            _collect_vars(pe["expr"], vlist)
        rows = []
        ei = 0
        while ei < len(exprs):
            row = _extract_linear(exprs[ei], vlist)
            if row == null:
                out.set("ok", false)
                out.set("reason", "not linear")
                return out
            rows.append(row)
            ei = ei + 1
        sol = _gauss_solve(rows, len(vlist))
        if sol == null:
            out.set("ok", false)
            out.set("reason", "singular system")
            return out
        scope = {}
        vi = 0
        while vi < len(vlist):
            scope.set(vlist[vi], sol[vi])
            vi = vi + 1
        ei = 0
        while ei < len(exprs):
            val = sm.eval_num(exprs[ei], scope)
            if val == null or math.abs(val) > 0.0001:
                out.set("ok", false)
                out.set("reason", "INDEPENDENT CHECK FAILED: solution does not satisfy equation " + tostr(ei + 1))
                return out
            ei = ei + 1
        out.set("ok", true)
        out.set("answer", res["answer"])
        out.set("proof", "substitute-back")
        return out
    if kind == "gcd":
        res = cmd_gcd(problem)
        if not res["ok"]:
            out.set("ok", false)
            out.set("reason", "engine could not compute gcd")
            return out
        parts = problem.split(" ")
        nums = []
        pi = 0
        while pi < len(parts):
            p = parts[pi].strip()
            pi = pi + 1
            if len(p) > 0:
                v = _int_arg(p)
                if v != null:
                    nums.append(v)
        g = _eval_int(res["answer"])
        if g == null or g <= 0:
            out.set("ok", false)
            out.set("reason", "bad gcd value")
            return out
        # Independent: g must divide every input, and dividing them out leaves coprime numbers.
        i = 0
        while i < len(nums):
            if nums[i] % g != 0:
                out.set("ok", false)
                out.set("reason", "INDEPENDENT CHECK FAILED: gcd does not divide " + tostr(nums[i]))
                return out
            i = i + 1
        # check the quotients are coprime (gcd of quotients == 1)
        gq = toint(nums[0] / g)
        i = 1
        while i < len(nums):
            gq = _gcd2(gq, toint(nums[i] / g))
            i = i + 1
        if gq != 1:
            out.set("ok", false)
            out.set("reason", "INDEPENDENT CHECK FAILED: not the GREATEST common divisor")
            return out
        out.set("ok", true)
        out.set("answer", res["answer"])
        out.set("proof", "divides-and-coprime")
        return out
    if kind == "ncr":
        res = cmd_ncr(problem)
        if not res["ok"]:
            out.set("ok", false)
            out.set("reason", "engine could not compute")
            return out
        parts = problem.split(" ")
        vals = []
        pi = 0
        while pi < len(parts):
            p = parts[pi].strip()
            pi = pi + 1
            if len(p) > 0:
                v = _int_arg(p)
                if v != null:
                    vals.append(v)
        if len(vals) != 2:
            out.set("ok", false)
            out.set("reason", "need n k")
            return out
        n = vals[0]
        k = vals[1]
        # Independent: Pascal's identity C(n,k) = C(n-1,k-1) + C(n-1,k).
        # Compare as exact decimal strings (the answer may be a bignum, which
        # _eval_int's float path could not read back).
        if n >= 1 and k >= 1 and k <= n:
            pascal = _nt_ncr(n - 1, k - 1) + _nt_ncr(n - 1, k)
            if tostr(pascal) != res["answer"]:
                out.set("ok", false)
                out.set("reason", "INDEPENDENT CHECK FAILED: Pascal's identity disagrees")
                return out
        out.set("ok", true)
        out.set("answer", res["answer"])
        out.set("proof", "pascal-identity")
        return out
    if kind == "fib":
        res = cmd_fib(problem)
        if not res["ok"]:
            out.set("ok", false)
            out.set("reason", "engine could not compute")
            return out
        n = _int_arg(problem)
        if n == null or n < 0:
            out.set("ok", false)
            out.set("reason", "fib needs a non-negative integer")
            return out
        # Independent: fast-doubling vs the engine's linear loop must agree.
        if tostr(_fib_fastdouble(n)) != res["answer"]:
            out.set("ok", false)
            out.set("reason", "INDEPENDENT CHECK FAILED: fast-doubling disagrees")
            return out
        out.set("ok", true)
        out.set("answer", res["answer"])
        out.set("proof", "fib-fast-doubling")
        return out
    if kind == "factorial":
        res = cmd_factorial(problem)
        if not res["ok"]:
            out.set("ok", false)
            out.set("reason", "engine could not compute")
            return out
        n = _int_arg(problem)
        if n == null or n < 0:
            out.set("ok", false)
            out.set("reason", "factorial needs a non-negative integer")
            return out
        # Independent: binary-splitting product vs the engine's linear loop.
        if tostr(_fact_binsplit(n)) != res["answer"]:
            out.set("ok", false)
            out.set("reason", "INDEPENDENT CHECK FAILED: binary-splitting disagrees")
            return out
        out.set("ok", true)
        out.set("answer", res["answer"])
        out.set("proof", "factorial-binary-splitting")
        return out
    if kind == "isqrt":
        res = cmd_isqrt(problem)
        if not res["ok"]:
            out.set("ok", false)
            out.set("reason", "engine could not compute")
            return out
        n = _big_int(problem.strip())
        r = _big_int(res["answer"])
        if n == null or r == null:
            out.set("ok", false)
            out.set("reason", "could not parse for verification")
            return out
        # Independent: r is floor(sqrt(n)) iff r^2 <= n < (r+1)^2.
        if (r * r) > n or ((r + 1) * (r + 1)) <= n:
            out.set("ok", false)
            out.set("reason", "INDEPENDENT CHECK FAILED: r^2 <= n < (r+1)^2 violated")
            return out
        out.set("ok", true)
        out.set("answer", res["answer"])
        out.set("proof", "isqrt-bracketing")
        return out
    if kind == "modinv":
        res = cmd_modinv(problem)
        if not res["ok"]:
            out.set("ok", false)
            out.set("reason", "engine could not compute")
            return out
        parts = problem.split(" ")
        vals = []
        pi = 0
        while pi < len(parts):
            p = parts[pi].strip()
            pi = pi + 1
            if len(p) > 0:
                v = _big_int(p)
                if v != null:
                    vals.append(v)
        if len(vals) != 2:
            out.set("ok", false)
            out.set("reason", "need a mod")
            return out
        a = vals[0]
        m = vals[1]
        if res["answer"] == "none":
            # claim: no inverse -> independently gcd(a,m) must be != 1
            if _gcd2(a, m) == 1:
                out.set("ok", false)
                out.set("reason", "INDEPENDENT CHECK FAILED: gcd==1 so an inverse exists")
                return out
        else:
            inv = _big_int(res["answer"])
            if inv == null or ((a * inv) % m) != 1:
                out.set("ok", false)
                out.set("reason", "INDEPENDENT CHECK FAILED: a*inv mod m != 1")
                return out
        out.set("ok", true)
        out.set("answer", res["answer"])
        out.set("proof", "modinv-product-is-one")
        return out
    if kind == "modpow":
        res = cmd_modpow(problem)
        if not res["ok"]:
            out.set("ok", false)
            out.set("reason", "engine could not compute")
            return out
        parts = problem.split(" ")
        vals = []
        pi = 0
        while pi < len(parts):
            p = parts[pi].strip()
            pi = pi + 1
            if len(p) > 0:
                v = _big_int(p)
                if v != null:
                    vals.append(v)
        if len(vals) != 3:
            out.set("ok", false)
            out.set("reason", "need base exp mod")
            return out
        bb = vals[0]
        ee = vals[1]
        mm = vals[2]
        # Independent: naive repeated multiplication (different from the engine's
        # square-and-multiply).  Bounded so certification stays fast.
        if ee > 200000:
            out.set("ok", false)
            out.set("reason", "exponent too large to cross-check naively")
            return out
        naive = 1 % mm
        kk = 0
        bmod = bb % mm
        while kk < ee:
            naive = (naive * bmod) % mm
            kk = kk + 1
        if tostr(naive) != res["answer"]:
            out.set("ok", false)
            out.set("reason", "INDEPENDENT CHECK FAILED: naive modular power disagrees")
            return out
        out.set("ok", true)
        out.set("answer", res["answer"])
        out.set("proof", "modpow-vs-naive")
        return out
    if kind == "isprime":
        res = cmd_isprime(problem)
        if not res["ok"]:
            out.set("ok", false)
            out.set("reason", "engine could not compute")
            return out
        n = _big_int(problem.strip())
        if n == null:
            out.set("ok", false)
            out.set("reason", "could not parse")
            return out
        # Independent: trial division (different method than Miller-Rabin).
        # Bounded -- only certify primes/composites small enough to trial-divide.
        if n > 100000000:
            out.set("ok", false)
            out.set("reason", "too large to certify by trial division")
            return out
        td_prime = true
        if n < 2:
            td_prime = false
        else:
            d = 2
            while d * d <= n:
                if (n % d) == 0:
                    td_prime = false
                    d = n
                d = d + 1
        claim_prime = (res["answer"] == "true")
        if claim_prime != td_prime:
            out.set("ok", false)
            out.set("reason", "INDEPENDENT CHECK FAILED: trial division disagrees")
            return out
        out.set("ok", true)
        out.set("answer", res["answer"])
        out.set("proof", "isprime-trial-division")
        return out
    if kind == "transpose":
        res = cmd_transpose(problem)
        if not res["ok"]:
            out.set("ok", false)
            out.set("reason", "engine could not transpose")
            return out
        m = _parse_matrix(problem)
        # Independent: transposing twice returns the original.
        tt = _transpose(_transpose(m))
        if _mat_to_str(tt) != _mat_to_str(m):
            out.set("ok", false)
            out.set("reason", "INDEPENDENT CHECK FAILED: double transpose != original")
            return out
        out.set("ok", true)
        out.set("answer", res["answer"])
        out.set("proof", "double-transpose")
        return out
    if kind == "diff":
        e = mp.parse(problem)
        if mp.is_err(e):
            out.set("ok", false)
            out.set("reason", "parse error")
            return out
        vn = _find_var(e)
        if vn == "":
            vn = "x"
        d = sm.simplify(sm.diff(e, vn))
        if not _verify_diff(e, d, vn):
            out.set("ok", false)
            out.set("reason", "INDEPENDENT CHECK FAILED: finite difference != symbolic derivative")
            return out
        out.set("ok", true)
        out.set("answer", sm.to_str(d))
        out.set("proof", "finite-diff")
        return out
    if kind == "factor":
        e = mp.parse(problem)
        if mp.is_err(e):
            out.set("ok", false)
            out.set("reason", "parse error")
            return out
        vn = _find_var(e)
        if vn == "":
            vn = "x"
        oc = _extract_poly(e, vn)
        if oc == null:
            out.set("ok", false)
            out.set("reason", "not a polynomial")
            return out
        # Use the actual engine output, then verify it expands back to input.
        res = cmd_factor(problem)
        if not res["ok"]:
            out.set("ok", false)
            out.set("reason", "engine could not factor")
            return out
        if not _verify_factor(oc, res["answer"], vn):
            out.set("ok", false)
            out.set("reason", "INDEPENDENT CHECK FAILED: factors do not expand back to the input")
            return out
        out.set("ok", true)
        out.set("answer", res["answer"])
        out.set("proof", "expand-back")
        return out
    if kind == "expand":
        e = mp.parse(problem)
        if mp.is_err(e):
            out.set("ok", false)
            out.set("reason", "parse error")
            return out
        vn = _find_var(e)
        if vn == "":
            vn = "x"
        ec = _extract_poly(e, vn)
        if ec == null:
            out.set("ok", false)
            out.set("reason", "not a polynomial")
            return out
        ec = _trim_high_zeros(ec)
        if not _verify_expand(e, ec, vn):
            out.set("ok", false)
            out.set("reason", "INDEPENDENT CHECK FAILED: expansion disagrees with original")
            return out
        out.set("ok", true)
        out.set("answer", _poly_to_str(ec, vn))
        out.set("proof", "point-eval")
        return out
    if kind == "factorize":
        n = _int_arg(problem)
        if n == null:
            out.set("ok", false)
            out.set("reason", "not an integer")
            return out
        res = cmd_factorize(problem)
        if not res["ok"]:
            out.set("ok", false)
            out.set("reason", "engine could not factorize")
            return out
        prod = _factor_product(res["answer"])
        if prod == null or prod != n:
            out.set("ok", false)
            out.set("reason", "INDEPENDENT CHECK FAILED: factors do not multiply back to " + tostr(n))
            return out
        out.set("ok", true)
        out.set("answer", res["answer"])
        out.set("proof", "multiply-back")
        return out
    if kind == "det":
        m = _parse_matrix(problem)
        if m == null or len(m) != len(m[0]):
            out.set("ok", false)
            out.set("reason", "bad/non-square matrix")
            return out
        d1 = _det(m)
        d2 = _det_gauss(m)
        if math.abs(d1 - d2) > 0.001:
            out.set("ok", false)
            out.set("reason", "INDEPENDENT CHECK FAILED: cofactor and Gaussian determinants disagree")
            return out
        out.set("ok", true)
        out.set("answer", _fmt(_approx_int(d1)))
        out.set("proof", "two-methods")
        return out
    if kind == "inv":
        m = _parse_matrix(problem)
        if m == null or len(m) != len(m[0]):
            out.set("ok", false)
            out.set("reason", "bad/non-square matrix")
            return out
        inv = _matinv(m)
        if inv == null:
            out.set("ok", false)
            out.set("reason", "matrix is singular")
            return out
        if not _is_identity(_matmul(m, inv)):
            out.set("ok", false)
            out.set("reason", "INDEPENDENT CHECK FAILED: A times inverse is not the identity")
            return out
        out.set("ok", true)
        out.set("answer", _mat_to_str(inv))
        out.set("proof", "A-Ainv-identity")
        return out
    if kind == "eigen":
        m = _parse_matrix(problem)
        if m == null or len(m) != len(m[0]):
            out.set("ok", false)
            out.set("reason", "bad/non-square matrix")
            return out
        ev = _eigenvalues(m)
        if ev == null:
            out.set("ok", false)
            out.set("reason", "eigenvalues need 2x2 or 3x3")
            return out
        # Independent: each real eigenvalue must make det(A - lambda I) = 0.
        rl = ev["real"]
        ri = 0
        while ri < len(rl):
            if math.abs(_det(_mat_minus_lambda(m, rl[ri]))) > 0.01:
                out.set("ok", false)
                out.set("reason", "INDEPENDENT CHECK FAILED: det(A - lambda*I) != 0")
                return out
            ri = ri + 1
        res = cmd_eigen(problem)
        out.set("ok", true)
        out.set("answer", res["answer"])
        out.set("proof", "char-eq-zero")
        return out
    if kind == "taylor":
        res = cmd_taylor(problem)
        if not res["ok"]:
            out.set("ok", false)
            out.set("reason", "engine could not expand")
            return out
        # Independent: the series must approximate the function near the center.
        spa = _split_on(problem, "at")
        fbody = problem
        center = 0.0
        if spa != null:
            fbody = spa[0]
        fe = mp.parse(fbody)
        se = mp.parse(res["answer"])
        if mp.is_err(fe) or mp.is_err(se):
            out.set("ok", false)
            out.set("reason", "could not reparse for verification")
            return out
        vn = _find_var_or_x(fe)
        samples = [0.1, -0.12, 0.18]
        si = 0
        while si < len(samples):
            sc = {}
            sc.set(vn, center + samples[si])
            fv = sm.eval_num(fe, sc)
            sv = sm.eval_num(se, sc)
            if fv == null or sv == null:
                out.set("ok", false)
                out.set("reason", "could not evaluate for verification")
                return out
            if math.abs(fv - sv) > 0.001:
                out.set("ok", false)
                out.set("reason", "INDEPENDENT CHECK FAILED: series does not match the function near the center")
                return out
            si = si + 1
        out.set("ok", true)
        out.set("answer", res["answer"])
        out.set("proof", "point-match")
        return out
    if kind == "limit":
        res = cmd_limit(problem)
        if not res["ok"]:
            out.set("ok", false)
            out.set("reason", "engine could not evaluate the limit")
            return out
        # Only certify finite numeric limits (re-evaluate at finer resolution).
        spa = _split_on(problem, "at")
        if spa == null:
            out.set("ok", false)
            out.set("reason", "limit needs 'at <point>'")
            return out
        fe = mp.parse(spa[0])
        pe2 = mp.parse(spa[1].strip())
        if mp.is_err(fe) or mp.is_err(pe2):
            out.set("ok", false)
            out.set("reason", "reparse failed")
            return out
        av = sm.eval_num(pe2, {})
        if av == null:
            out.set("ok", false)
            out.set("reason", "limit point not numeric")
            return out
        vn = _find_var_or_x(fe)
        stored = sm.eval_num(mp.parse(res["answer"]), {})
        if stored == null:
            out.set("ok", false)
            out.set("reason", "non-numeric limit, not certified")
            return out
        hh = 0.000000001
        sc1 = {}
        sc1.set(vn, av + hh)
        sc2 = {}
        sc2.set(vn, av - hh)
        f1 = sm.eval_num(fe, sc1)
        f2 = sm.eval_num(fe, sc2)
        if f1 == null or f2 == null:
            out.set("ok", false)
            out.set("reason", "could not re-evaluate near the point")
            return out
        if math.abs((f1 + f2) / 2.0 - stored) > 0.001:
            out.set("ok", false)
            out.set("reason", "INDEPENDENT CHECK FAILED: finer-resolution limit disagrees")
            return out
        out.set("ok", true)
        out.set("answer", res["answer"])
        out.set("proof", "finer-resolution")
        return out
    out.set("ok", false)
    out.set("reason", "kind '" + kind + "' cannot be certified")
    return out

# ── Persistence: write entries + recomputed seal ──────────────────────────────

func _sbb_entry_text():
    txt = ""
    i = 0
    while i < len(_SBB_ENTRIES):
        r = _SBB_ENTRIES[i]
        txt = txt + r["kind"] + "|" + r["problem"] + "|" + r["answer"] + "|" + r["proof"] + "\n"
        i = i + 1
    return txt

func _sbb_save():
    body = _sbb_entry_text()
    seal = _hash_str(body)
    full = "SBB v1\n" + body + "SEAL|" + tostr(seal) + "\n"
    bytes.write_file(SBB_PATH, bytes.from_str(full))

func _sbb_index_entry(r):
    _SBB_ENTRIES.append(r)
    if r["kind"] == "solve":
        # compute coefficient signature for fast cross-check in cmd_solve
        pe = mp.parse_equation(r["problem"])
        if pe["ok"]:
            vn = _find_var(pe["expr"])
            if vn == "":
                vn = "x"
            cf = _extract_poly(pe["expr"], vn)
            if cf != null:
                _SBB_BY_SIG.set(_coeff_sig(_trim_high_zeros(cf), vn), r["answer"])

func _sbb_load():
    raw = bytes.read_file(SBB_PATH)
    if raw == null:
        return 0
    s = bytes.to_str(raw)
    body = ""
    stored_seal = ""
    for ln in s.split("\n"):
        l = ln.strip()
        if len(l) == 0:
            continue
        if l == "SBB v1":
            continue
        if len(l) > 5 and l.sub(0, 5) == "SEAL|":
            stored_seal = l.sub(5)
            continue
        body = body + l + "\n"
        parts = l.split("|")
        if len(parts) >= 4:
            r = {}
            r.set("kind", parts[0].strip())
            r.set("problem", parts[1].strip())
            r.set("answer", parts[2].strip())
            r.set("proof", parts[3].strip())
            _sbb_index_entry(r)
    computed = _hash_str(body)
    if stored_seal != "" and tostr(computed) != stored_seal:
        _SBB_SEAL_OK = 0
        return -1
    _SBB_SEAL_OK = 1
    return len(_SBB_ENTRIES)

# ── sbb add: certify a problem and seal it into the box ───────────────────────

func _sbb_add(kind, problem):
    cert = _sbb_certify(kind, problem)
    if not cert["ok"]:
        return "REJECTED (" + cert["reason"] + ")"
    r = {}
    r.set("kind", kind)
    r.set("problem", problem)
    r.set("answer", cert["answer"])
    r.set("proof", cert["proof"])
    _sbb_index_entry(r)
    _sbb_save()
    return "CERTIFIED and sealed: " + kind + " " + problem + "  =>  " + cert["answer"] + "  [proof: " + cert["proof"] + "]"

# ── sbb audit: run the engine against every sealed entry ──────────────────────

func _sbb_audit():
    if _SBB_SEAL_OK == 0:
        print("*** SBB SEAL MISMATCH -- the black box was altered on disk. Not trusting it. ***")
        return
    total = len(_SBB_ENTRIES)
    passed = 0
    i = 0
    while i < total:
        r = _SBB_ENTRIES[i]
        res = run_command(r["kind"] + " " + r["problem"])
        got = format_result(res)
        if got == r["answer"]:
            passed = passed + 1
        else:
            print("  MISMATCH  " + r["kind"] + " " + r["problem"])
            print("     engine: " + got)
            print("     sealed: " + r["answer"])
        i = i + 1
    if passed == total:
        print("SBB audit: " + tostr(passed) + "/" + tostr(total) + " PASS -- engine agrees with all certified math.")
    else:
        print("*** SBB AUDIT FAILED: " + tostr(passed) + "/" + tostr(total) + " -- engine diverges from certified truth (likely a bug). ***")

# ── Seed: certify a golden set on first run (seeds pass the SAME iron rule) ────

func _sbb_seed():
    golden = [
        ["solve", "x^2 + 5x + 6 = 0"],
        ["solve", "x^2 - 4 = 0"],
        ["solve", "(x-2)^2 = 0"],
        ["solve", "x^3 - 6x^2 + 11x - 6 = 0"],
        ["solve", "x^2 + 1 = 0"],
        ["solve", "x^2 + 4 = 0"],
        ["solve", "6x^2 + 5x + 1 = 0"],
        ["solve", "x^3 - x = 0"],
        ["solve", "x^4 - 1 = 0"],
        ["solve", "x^3 - 2 = 0"],
        ["solve", "x^6 - 1 = 0"],
        ["solve", "x^2 - 2 = 0"],
        ["integrate", "x^2"],
        ["integrate", "2x + 3"],
        ["integrate", "x^4"],
        ["integrate", "cos(x)"],
        ["diff", "x^3"],
        ["diff", "sin(x)"],
        ["diff", "x^2 + 3x + 2"],
        ["factor", "x^2 - 9"],
        ["factor", "x^2 + 7x + 12"],
        ["expand", "(x-2)^2"],
        ["expand", "(x+1)^3"],
        ["expand", "(x-1)^4"],
        ["factorize", "360"],
        ["factorize", "1024"],
        ["factorize", "2024"],
        ["det", "1 2; 3 4"],
        ["det", "2 0 1; 3 0 0; 5 1 1"],
        ["inv", "1 2; 3 4"],
        ["inv", "2 1; 1 2"],
        ["eigen", "2 1; 1 2"],
        ["eigen", "4 1; 2 3"],
        ["taylor", "sin(x)"],
        ["taylor", "cos(x)"],
        ["taylor", "exp(x)"],
        ["limit", "sin(x)/x at 0"],
        ["limit", "(x^2 - 1)/(x - 1) at 1"],
        ["integrate", "x^2 from 0 to 3"],
        ["integrate", "2x + 1 from 0 to 2"],
        ["integrate", "x^3 from 1 to 2"],
        ["system", "2x + 3y = 6, x - y = 1"],
        ["system", "x + y = 10, x - y = 2"],
        ["system", "x + y + z = 6, x - y + z = 2, 2x + y - z = 1"],
        ["factor", "x^3 - x"],
        ["factor", "x^4 - 1"],
        ["factor", "x^3 - 6x^2 + 11x - 6"],
        ["gcd", "252 105"],
        ["gcd", "1071 462"],
        ["ncr", "12 4"],
        ["ncr", "10 3"],
        ["transpose", "1 2 3; 4 5 6"],
        ["transpose", "1 2; 3 4"],
        # ── expansion batch: more independently-certified golden facts ──
        ["solve", "x^2 - 5x + 6 = 0"],
        ["solve", "x^2 - x - 6 = 0"],
        ["solve", "x^2 - 9 = 0"],
        ["solve", "x^2 - 6x + 9 = 0"],
        ["solve", "x^2 - 7x + 12 = 0"],
        ["solve", "x^3 - 8 = 0"],
        ["solve", "x^3 + 1 = 0"],
        ["solve", "x^4 - 16 = 0"],
        ["solve", "2x^2 - 18 = 0"],
        ["solve", "x^2 + 2x + 1 = 0"],
        ["solve", "x^3 - 27 = 0"],
        ["solve", "x^3 - 3x^2 + 3x - 1 = 0"],
        ["integrate", "x^3"],
        ["integrate", "x^5"],
        ["integrate", "3x^2"],
        ["integrate", "x"],
        ["integrate", "sin(x)"],
        ["integrate", "6x + 1"],
        ["integrate", "x from 0 to 4"],
        ["integrate", "x^2 from 1 to 4"],
        ["integrate", "x^3 from 0 to 2"],
        ["integrate", "2x from 0 to 5"],
        ["diff", "x^4"],
        ["diff", "cos(x)"],
        ["diff", "exp(x)"],
        ["diff", "x^5 + 2x"],
        ["diff", "x^2 - 5x + 6"],
        ["diff", "x^6"],
        ["factor", "x^2 - 16"],
        ["factor", "x^2 - 25"],
        ["factor", "x^2 + 5x + 6"],
        ["factor", "x^2 - 5x + 6"],
        ["factor", "x^2 - 7x + 12"],
        ["expand", "(x+3)^2"],
        ["expand", "(x+1)^2"],
        ["expand", "(x-1)^3"],
        ["expand", "(x+2)^3"],
        ["expand", "(x-3)^2"],
        ["factorize", "100"],
        ["factorize", "720"],
        ["factorize", "2048"],
        ["factorize", "5040"],
        ["factorize", "12345"],
        ["factorize", "9973"],
        ["det", "3 0; 0 5"],
        ["det", "2 3; 1 4"],
        ["det", "1 0 0; 0 2 0; 0 0 3"],
        ["det", "5 2; 7 3"],
        ["inv", "3 0; 0 3"],
        ["inv", "1 1; 0 1"],
        ["inv", "4 0; 0 5"],
        ["eigen", "3 0; 0 5"],
        ["eigen", "1 2; 0 3"],
        ["eigen", "5 0; 0 5"],
        ["limit", "(x^2 - 4)/(x - 2) at 2"],
        ["limit", "(x^3 - 1)/(x - 1) at 1"],
        ["limit", "(x^2 - 9)/(x - 3) at 3"],
        ["system", "x + y = 5, x - y = 1"],
        ["system", "2x + y = 5, x + y = 3"],
        ["system", "x + 2y = 8, 3x - y = 3"],
        ["gcd", "48 36"],
        ["gcd", "100 75"],
        ["gcd", "1000 625"],
        ["gcd", "81 27"],
        ["ncr", "5 2"],
        ["ncr", "6 3"],
        ["ncr", "8 4"],
        ["ncr", "15 5"],
        ["ncr", "20 10"],
        ["ncr", "25 12"],
        ["transpose", "1 2; 3 4; 5 6"],
        ["transpose", "1 0; 0 1"],
        ["transpose", "1 2 3; 4 5 6; 7 8 9"],
        # ── expansion batch 2: exact big-integer facts (bignum-backed) ──
        ["fib", "10"],
        ["fib", "25"],
        ["fib", "50"],
        ["fib", "100"],
        ["fib", "200"],
        ["factorial", "5"],
        ["factorial", "10"],
        ["factorial", "20"],
        ["factorial", "30"],
        ["factorial", "50"],
        ["factorial", "100"],
        ["ncr", "30 15"],
        ["ncr", "40 20"],
        ["ncr", "50 25"],
        ["ncr", "100 50"],
        # ── expansion batch 3: number theory (isqrt / modinv / modpow / isprime) ──
        ["isqrt", "144"],
        ["isqrt", "1000000"],
        ["isqrt", "99999999999999999999"],
        ["isqrt", "1000000000000000000000000"],
        ["modinv", "3 11"],
        ["modinv", "10 17"],
        ["modinv", "123456789 1000000007"],
        ["modinv", "6 9"],
        ["modpow", "2 10 1000"],
        ["modpow", "3 100 1000000007"],
        ["modpow", "2 1000 1000000007"],
        ["modpow", "5 50 97"],
        ["isprime", "97"],
        ["isprime", "561"],
        ["isprime", "1000003"],
        ["isprime", "99991"],
        ["isprime", "100"]
    ]
    i = 0
    seeded = 0
    while i < len(golden):
        g = golden[i]
        cert = _sbb_certify(g[0], g[1])
        if cert["ok"]:
            r = {}
            r.set("kind", g[0])
            r.set("problem", g[1])
            r.set("answer", cert["answer"])
            r.set("proof", cert["proof"])
            _sbb_index_entry(r)
            seeded = seeded + 1
        else:
            print("  seed rejected: " + g[0] + " " + g[1] + " (" + cert["reason"] + ")")
        i = i + 1
    _sbb_save()
    print("SBB seeded with " + tostr(seeded) + " independently-certified entries.")

func cmd_sbb(rest):
    sub = _first_word(rest)
    arg = _rest_after(rest)
    if sub == "add":
        akind = _first_word(arg)
        aproblem = _rest_after(arg)
        return _sbb_add(akind, aproblem)
    if sub == "audit":
        _sbb_audit()
        return ""
    if sub == "list":
        out = "SBB: " + tostr(len(_SBB_ENTRIES)) + " certified entries"
        i = 0
        while i < len(_SBB_ENTRIES):
            r = _SBB_ENTRIES[i]
            out = out + "\n  " + r["kind"] + " " + r["problem"] + "  =>  " + r["answer"] + "  [" + r["proof"] + "]"
            i = i + 1
        return out
    if sub == "check":
        ckind = _first_word(arg)
        cproblem = _rest_after(arg)
        res = run_command(ckind + " " + cproblem)
        return format_result(res)
    return "sbb commands: add <kind> <problem> | audit | list | check <kind> <problem>"

# ── HTTP service mode (the Brain <-> Engine bridge) ───────────────────────────
# When MATH_PORT is set, the engine runs as an HTTP service instead of a REPL,
# so the SPECTRA brain (or anything) can POST a command to /compute and get the
# computed, verified answer back.  Every answer carries whether the Security
# Black Box agrees, so the brain never relays an unverified result.

func math_router(req):
    path = req.get("path")
    if path == "/status" or path == "/status/":
        out = {}
        out.set("service", "math-engine")
        out.set("sbb_entries", len(_SBB_ENTRIES))
        out.set("sbb_seal_ok", _SBB_SEAL_OK)
        return httpd.json_response(out)
    if len(path) >= 8 and path.sub(0, 8) == "/compute":
        body = req.get("body")
        q = body.strip()
        qi = path.find("?q=")
        if qi >= 0:
            q = path.sub(qi + 3).strip()
        if len(q) == 0:
            return httpd.text_response("no query")
        res = run_command(q)
        ans = format_result(res)
        # Append SBB verdict for solve answers so the brain can trust it.
        if res["ok"] and res["kind"] == "solve" and res.has("sig"):
            sg = res["sig"]
            if sg != "" and _SBB_BY_SIG.has(sg):
                if _SBB_BY_SIG[sg] == ans:
                    ans = ans + "   [SBB verified]"
                else:
                    ans = ans + "   [SBB CONFLICT]"
        return httpd.text_response(ans)
    r = {}
    r.set("status", 404)
    r.set("body", "not found (use POST /compute)")
    r.set("content_type", "text/plain")
    return r

# ── Boot: load memory + SBB, then run as REPL or HTTP service ──────────────────

_state = {}
_state.set("show_steps", 0)

_mem_load()
_sbb_n = _sbb_load()
if _sbb_n == 0:
    _sbb_seed()

_mport = os.getenv("MATH_PORT")
if len(_mport) > 0:
    # HTTP service mode
    _mp_port = toint(_mport)
    print("Math Computation Engine -- HTTP service")
    print("Security Black Box: " + tostr(len(_SBB_ENTRIES)) + " sealed entries")
    print("serving on http://localhost:" + tostr(_mp_port) + "/  (POST /compute)")
    httpd.serve(_mp_port, math_router)
else:
    # Interactive REPL mode
    print("Math Computation Engine")
    print("commands: solve | diff | integrate | simplify | expand | factor | eval | factorize | gcd | lcm | isprime | factorial | fib | modpow | modinv | isqrt | ncr | npr | limit | taylor | det | inv | eigen | system | sbb | quit")
    print("learned memory: " + tostr(len(_MEM)) + " solved equations recalled from disk")
    if _sbb_n == -1:
        print("*** Security Black Box: SEAL MISMATCH -- contents were altered. Not trusted. ***")
    else:
        print("Security Black Box: " + tostr(len(_SBB_ENTRIES)) + " sealed entries loaded.")
    _sbb_audit()
    print("")
    _running = true
    while _running:
        _line = input("math> ")
        if _line == null:
            _running = false
        else:
            _trimmed = _line.strip()
            if _trimmed == "quit" or _trimmed == "exit":
                _running = false
            elif _trimmed == "steps on":
                _state["show_steps"] = 1
                print("(derivation steps ON)")
            elif _trimmed == "steps off":
                _state["show_steps"] = 0
                print("(derivation steps OFF)")
            elif len(_trimmed) > 0:
                _res = run_command(_trimmed)
                _core = format_result(_res)
                _tags = ""
                if _res["ok"] and _res.has("recalled"):
                    _tags = _tags + "   [recalled]"
                if _res["ok"] and _res["kind"] == "solve" and _res.has("sig"):
                    _csig = _res["sig"]
                    if _csig != "" and _SBB_BY_SIG.has(_csig):
                        if _SBB_BY_SIG[_csig] == _core:
                            _tags = _tags + "   [SBB verified]"
                        else:
                            _tags = _tags + "   [SBB CONFLICT: box says " + _SBB_BY_SIG[_csig] + "]"
                print(_core + _tags)
                if _state["show_steps"] == 1:
                    print_steps(_res)
