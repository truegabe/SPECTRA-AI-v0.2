# ============================================================================
#  MEDIC  --  autonomous, non-stop grow + heal daemon (pure SPECTRA, no LLM)
#
#  GROW : every cycle it generates a math fact and computes it TWO independent
#         ways; only if both agree is the fact sealed into its knowledge base.
#  HEAL : it keeps a verified backup; if the knowledge file's seal ever breaks
#         (corruption/tampering) it restores from backup, and it periodically
#         re-verifies stored facts by recomputing them.
#
#  Everything it does is printed live AND appended to medic.log.
#  Files (next to this script):
#     medic_knowledge.dat   the growing, sealed knowledge base (human-readable)
#     medic_knowledge.bak   last known-good backup
#     medic_state.dat       the cycle counter (so it resumes after a restart)
#     medic.log             a running log of everything it changed
# ============================================================================
import os
import datetime
import bytes
import math

KNOW_PATH  = "medic_knowledge.dat"
BAK_PATH   = "medic_knowledge.bak"
STATE_PATH = "medic_state.dat"
LOG_PATH   = "medic.log"
FACT_CAP   = 2000            # stop growing here; keep guarding forever
CYCLE_MS   = 700            # pause between cycles so the feed is watchable

# All mutable state lives in one map so functions mutate it by reference.
_M = {}
_M.set("facts", [])
_M.set("seen", {})
_M.set("n", 0)
_M.set("cycles", 0)
_M.set("grown", 0)
_M.set("anomalies", 0)
_M.set("heals", 0)
_M.set("audited", 0)
_M.set("guard_idx", 0)
_M.set("start_ms", 0)

# ── hashing / seal (same djb2 the engine's SBB uses) ─────────────────────────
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

# ── file helpers (null-safe) ─────────────────────────────────────────────────
func _read_text(path):
    if not os.isfile(path):
        return null
    raw = bytes.read_file(path)
    if raw == null:
        return null
    return bytes.to_str(raw)

func _write_text(path, s):
    bytes.write_file(path, bytes.from_str(s))

# ── two-independent-method math (all arbitrary precision) ────────────────────
func _fact_linear(k):
    r = 1
    i = 2
    while i <= k:
        r = r * i
        i = i + 1
    return r

func _fact_prod(a, b):
    if a > b:
        return 1
    if a == b:
        return a
    mid = (a + b) / 2
    return _fact_prod(a, mid) * _fact_prod(mid + 1, b)

func _fact_binsplit(k):
    if k < 2:
        return 1
    return _fact_prod(2, k)

func _fib_iter(k):
    a = 0
    b = 1
    i = 0
    while i < k:
        t = a + b
        a = b
        b = t
        i = i + 1
    return a

func _fib_pair(k):
    if k == 0:
        return [0, 1]
    p = _fib_pair(k / 2)
    a = p[0]
    b = p[1]
    c = a * (2 * b - a)
    d = a * a + b * b
    if (k % 2) == 0:
        return [c, d]
    return [d, c + d]

func _fib_fast(k):
    return _fib_pair(k)[0]

func _sum_loop(k):
    s = 0
    i = 1
    while i <= k:
        s = s + i
        i = i + 1
    return s

func _sum_formula(k):
    return k * (k + 1) / 2

func _sumsq_loop(k):
    s = 0
    i = 1
    while i <= k:
        s = s + i * i
        i = i + 1
    return s

func _sumsq_formula(k):
    return k * (k + 1) * (2 * k + 1) / 6

func _pow_mul(a, b):
    r = 1
    i = 0
    while i < b:
        r = r * a
        i = i + 1
    return r

func _isqrt_newton(m):
    if m < 2:
        return m
    x = m
    y = (x + 1) / 2
    while y < x:
        x = y
        y = (x + m / x) / 2
    return x

func _isqrt_bin(m):
    if m < 2:
        return m
    lo = 1
    hi = m
    while lo < hi:
        mid = (lo + hi + 1) / 2
        if mid * mid <= m:
            lo = mid
        else:
            hi = mid - 1
    return lo

# ── candidate fact: map the counter to a (kind, param) and compute both ways ──
func _candidate():
    n = _M["n"]
    kind = n % 6
    idx = n / 6
    res = {}
    if kind == 0:
        k = 5 + (idx % 300)
        res.set("key", "factorial:" + tostr(k))
        res.set("label", "factorial(" + tostr(k) + ")")
        res.set("a", _fact_linear(k))
        res.set("b", _fact_binsplit(k))
        res.set("ma", "linear")
        res.set("mb", "binsplit")
    elif kind == 1:
        k = 5 + (idx % 1500)
        res.set("key", "fib:" + tostr(k))
        res.set("label", "fib(" + tostr(k) + ")")
        res.set("a", _fib_iter(k))
        res.set("b", _fib_fast(k))
        res.set("ma", "iterative")
        res.set("mb", "fast-doubling")
    elif kind == 2:
        k = 10 + (idx % 9000)
        res.set("key", "sum:" + tostr(k))
        res.set("label", "sum(1.." + tostr(k) + ")")
        res.set("a", _sum_loop(k))
        res.set("b", _sum_formula(k))
        res.set("ma", "loop")
        res.set("mb", "formula")
    elif kind == 3:
        k = 10 + (idx % 9000)
        res.set("key", "sumsq:" + tostr(k))
        res.set("label", "sumsq(1.." + tostr(k) + ")")
        res.set("a", _sumsq_loop(k))
        res.set("b", _sumsq_formula(k))
        res.set("ma", "loop")
        res.set("mb", "formula")
    elif kind == 4:
        k = 2 + (idx % 400)
        res.set("key", "pow2:" + tostr(k))
        res.set("label", "2^" + tostr(k))
        res.set("a", 2 ** k)
        res.set("b", _pow_mul(2, k))
        res.set("ma", "sqr-multiply")
        res.set("mb", "repeat-multiply")
    else:
        m = 2 + (idx % 100000)
        res.set("key", "isqrt:" + tostr(m))
        res.set("label", "isqrt(" + tostr(m) + ")")
        res.set("a", _isqrt_newton(m))
        res.set("b", _isqrt_bin(m))
        res.set("ma", "newton")
        res.set("mb", "binary-search")
    res.set("ok", tostr(res["a"]) == tostr(res["b"]))
    res.set("val", tostr(res["a"]))
    return res

# Recompute a stored fact's value (single method) for guard re-verification.
func _recompute(kind, param):
    if kind == "factorial":
        return tostr(_fact_binsplit(param))
    if kind == "fib":
        return tostr(_fib_fast(param))
    if kind == "sum":
        return tostr(_sum_formula(param))
    if kind == "sumsq":
        return tostr(_sumsq_formula(param))
    if kind == "pow2":
        return tostr(2 ** param)
    if kind == "isqrt":
        return tostr(_isqrt_bin(param))
    return null

# ── fact-line helpers:  "kind:param|value" ───────────────────────────────────
func _fact_key(line):
    p = line.find("|")
    if p < 0:
        return line
    return line.sub(0, p)

func _fact_value(line):
    p = line.find("|")
    if p < 0:
        return ""
    return line.sub(p + 1)

# ── persistence + seal ───────────────────────────────────────────────────────
func _blob(facts):
    out = ""
    i = 0
    while i < len(facts):
        if i > 0:
            out = out + "\n"
        out = out + facts[i]
        i = i + 1
    return out

func _save():
    facts = _M["facts"]
    blob = _blob(facts)
    seal = _hash_str(blob)
    full = blob
    if len(facts) > 0:
        full = full + "\n"
    full = full + "SEAL:" + tostr(seal)
    _write_text(KNOW_PATH, full)

func _backup():
    raw = bytes.read_file(KNOW_PATH)
    if raw != null:
        bytes.write_file(BAK_PATH, raw)

# parse a knowledge file: returns map { exists, ok, facts }
func _parse_file(path):
    s = _read_text(path)
    out = {}
    if s == null:
        out.set("exists", false)
        out.set("ok", false)
        out.set("facts", [])
        return out
    lines = s.split("\n")
    facts = []
    stored = ""
    i = 0
    while i < len(lines):
        l = lines[i]
        i = i + 1
        if len(l) >= 5 and l.sub(0, 5) == "SEAL:":
            stored = l.sub(5)
        elif len(l.strip()) > 0:
            facts.append(l)
    okseal = false
    if stored != "":
        if tostr(_hash_str(_blob(facts))) == stored:
            okseal = true
    out.set("exists", true)
    out.set("ok", okseal)
    out.set("facts", facts)
    return out

func _rebuild_seen():
    seen = {}
    facts = _M["facts"]
    i = 0
    while i < len(facts):
        seen.set(_fact_key(facts[i]), 1)
        i = i + 1
    _M.set("seen", seen)

func _restore():
    r = _parse_file(BAK_PATH)
    if r["exists"] and r["ok"]:
        raw = bytes.read_file(BAK_PATH)
        if raw != null:
            bytes.write_file(KNOW_PATH, raw)
        _M.set("facts", r["facts"])
        _rebuild_seen()
        return true
    return false

# ── live feed ────────────────────────────────────────────────────────────────
func _disp(v):
    s = tostr(v)
    if len(s) <= 30:
        return s
    return s.sub(0, 16) + "..." + s.sub(len(s) - 6) + " (" + tostr(len(s)) + " digits)"

func _pad(s, w):
    out = s
    while len(out) < w:
        out = out + " "
    return out

func _say(msg):
    el = (datetime.now_ms() - _M["start_ms"]) / 1000
    line = "[t+" + _pad(tostr(el) + "s", 6) + "| cyc " + _pad(tostr(_M["cycles"]), 5) + "] " + msg
    print(line)
    bytes.append_file(LOG_PATH, bytes.from_str(line + "\n"))

func _status():
    _say("STATUS  facts=" + tostr(len(_M["facts"])) + "  grown=" + tostr(_M["grown"]) + "  audited=" + tostr(_M["audited"]) + "  heals=" + tostr(_M["heals"]) + "  anomalies=" + tostr(_M["anomalies"]) + "  attempts=" + tostr(_M["n"]))

# ── one grow step ────────────────────────────────────────────────────────────
func _grow():
    c = _candidate()
    _M.set("n", _M["n"] + 1)
    if not c["ok"]:
        _M.set("anomalies", _M["anomalies"] + 1)
        _say("ANOMALY " + c["label"] + "  " + c["ma"] + "=" + _disp(c["a"]) + " vs " + c["mb"] + "=" + _disp(c["b"]) + "  -- METHODS DISAGREE!")
        return
    seen = _M["seen"]
    key = c["key"]
    if seen.has(key):
        return    # already known; counts as a silent re-check
    if len(_M["facts"]) >= FACT_CAP:
        return    # knowledge base full; switch to pure guard mode
    facts = _M["facts"]
    facts.append(key + "|" + c["val"])
    seen.set(key, 1)
    _M.set("grown", _M["grown"] + 1)
    _save()
    _backup()
    _say("GROW    " + _pad(c["label"], 18) + "= " + _pad(_disp(c["a"]), 32) + "[" + c["ma"] + " == " + c["mb"] + "]  SEALED  (facts: " + tostr(len(facts)) + ")")

# ── one guard step ───────────────────────────────────────────────────────────
func _guard():
    # 1) integrity of the on-disk knowledge file
    r = _parse_file(KNOW_PATH)
    if r["exists"] and not r["ok"]:
        if _restore():
            _M.set("heals", _M["heals"] + 1)
            _say("HEAL    knowledge file seal MISMATCH -> restored from backup  (facts: " + tostr(len(_M["facts"])) + ")")
        else:
            _M.set("heals", _M["heals"] + 1)
            _say("HEAL    seal MISMATCH and no good backup -> re-sealed current memory")
            _save()
            _backup()
        return
    # 2) re-verify one stored fact by recomputation
    facts = _M["facts"]
    if len(facts) == 0:
        return
    gi = _M["guard_idx"] % len(facts)
    _M.set("guard_idx", gi + 1)
    line = facts[gi]
    key = _fact_key(line)
    cp = key.find(":")
    if cp < 0:
        return
    kind = key.sub(0, cp)
    param = toint(key.sub(cp + 1))
    got = _recompute(kind, param)
    _M.set("audited", _M["audited"] + 1)
    if got != null and got != _fact_value(line):
        _M.set("anomalies", _M["anomalies"] + 1)
        _say("GUARD   re-verify FAILED for " + key + "  -- recompute differs! (memory may be corrupt)")
        if _restore():
            _M.set("heals", _M["heals"] + 1)
            _say("HEAL    restored knowledge from backup")

# ── boot ─────────────────────────────────────────────────────────────────────
func _boot_load():
    # resume the attempt counter
    st = _read_text(STATE_PATH)
    if st != null:
        nn = toint(st.strip())
        if nn > 0:
            _M.set("n", nn)
    r = _parse_file(KNOW_PATH)
    if not r["exists"]:
        _say("BOOT    no prior knowledge -> starting fresh")
        return
    if r["ok"]:
        _M.set("facts", r["facts"])
        _rebuild_seen()
        _say("BOOT    loaded " + tostr(len(r["facts"])) + " verified facts, seal OK")
        return
    # corrupted
    if _restore():
        _M.set("heals", _M["heals"] + 1)
        _say("BOOT    knowledge seal MISMATCH -> HEALED from backup (" + tostr(len(_M["facts"])) + " facts)")
    else:
        _say("BOOT    knowledge corrupt and no good backup -> starting fresh")
        _M.set("facts", [])
        _rebuild_seen()

_M.set("start_ms", datetime.now_ms())
print("============================================================")
print("  MEDIC -- autonomous grow + heal   (close window / Ctrl-C to stop)")
print("============================================================")
_boot_load()

# ── main loop: never stops on its own ────────────────────────────────────────
_running = true
while _running:
    _M.set("cycles", _M["cycles"] + 1)
    _grow()
    if (_M["cycles"] % 5) == 0:
        _guard()
    if (_M["cycles"] % 20) == 0:
        _status()
    _write_text(STATE_PATH, tostr(_M["n"]))
    os.sleep(CYCLE_MS)
