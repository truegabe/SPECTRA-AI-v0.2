# stdlib/symmath.sp -- Symbolic mathematics for SPECTRA
# Equivalent to Python's SymPy (basic subset).
#
# Expression tree nodes (all dicts with "type" field):
#   {type:"num", v:5}
#   {type:"var", n:"x"}
#   {type:"add", l:..., r:...}
#   {type:"sub", l:..., r:...}
#   {type:"mul", l:..., r:...}
#   {type:"div", l:..., r:...}
#   {type:"pow", b:..., e:...}
#   {type:"neg", a:...}
#   {type:"fn",  n:"sin", a:...}
#
# API:
#   sym(name)          -- symbolic variable  e.g. sym("x")
#   num(v)             -- symbolic number    e.g. num(5)
#   sadd(a,b)          -- a + b
#   ssub(a,b)          -- a - b
#   smul(a,b)          -- a * b
#   sdiv(a,b)          -- a / b
#   spow(b,e)          -- b ^ e
#   sneg(a)            -- -a
#   sfn(name,a)        -- sin(a), cos(a), exp(a), ln(a)
#   to_str(e)          -- human-readable string
#   subs(e, scope)     -- evaluate/substitute: scope={"x":2,"y":3}
#   simplify(e)        -- algebraic simplification
#   expand(e)          -- expand products: (x+1)*(x+2) -> x^2+3x+2
#   diff(e, var)       -- differentiate with respect to var name
#   solve_linear(e,var)-- solve e=0 for var (linear only)
#   is_zero(e)         -- true if expression is numerically 0
#   is_one(e)          -- true if expression is numerically 1

import math

# ── Constructors ──────────────────────────────────────────────────────────────

func sym(name):
    e = {}
    e.set("type", "var")
    e.set("n", name)
    return e

func num(v):
    e = {}
    e.set("type", "num")
    e.set("v", v * 1.0)
    return e

func sadd(a, b):
    e = {}
    e.set("type", "add")
    e.set("l", a)
    e.set("r", b)
    return e

func ssub(a, b):
    e = {}
    e.set("type", "sub")
    e.set("l", a)
    e.set("r", b)
    return e

func smul(a, b):
    e = {}
    e.set("type", "mul")
    e.set("l", a)
    e.set("r", b)
    return e

func sdiv(a, b):
    e = {}
    e.set("type", "div")
    e.set("l", a)
    e.set("r", b)
    return e

func spow(b, e2):
    e = {}
    e.set("type", "pow")
    e.set("b", b)
    e.set("e", e2)
    return e

func sneg(a):
    e = {}
    e.set("type", "neg")
    e.set("a", a)
    return e

func sfn(name, a):
    e = {}
    e.set("type", "fn")
    e.set("n", name)
    e.set("a", a)
    return e

# ── Type checks ───────────────────────────────────────────────────────────────

func is_num(e):
    return e["type"] == "num"

func is_var(e):
    return e["type"] == "var"

func is_zero(e):
    return is_num(e) and e["v"] == 0.0

func is_one(e):
    return is_num(e) and e["v"] == 1.0

func is_neg_one(e):
    return is_num(e) and e["v"] == -1.0

func get_num(e):
    return e["v"]

func _int_str(v):
    iv = toint(v)
    if iv * 1.0 == v:
        return tostr(iv)
    return tostr(v)

# ── String representation ─────────────────────────────────────────────────────
# Precedence: num/var=5, pow=4, neg=3, mul/div=2, add/sub=1

func _prec(e):
    t = e["type"]
    if t == "num" or t == "var" or t == "fn":
        return 5
    if t == "pow":
        return 4
    if t == "neg":
        return 3
    if t == "mul" or t == "div":
        return 2
    return 1

func _paren(e, parent_prec):
    s = to_str(e)
    if _prec(e) < parent_prec:
        return "(" + s + ")"
    return s

func to_str(e):
    t = e["type"]
    if t == "num":
        v = e["v"]
        iv = toint(v)
        if iv * 1.0 == v:
            return tostr(iv)
        return tostr(v)
    if t == "var":
        return e["n"]
    if t == "neg":
        a = e["a"]
        if is_num(a):
            return "-" + to_str(a)
        return "-" + _paren(a, 3)
    if t == "add":
        ls = to_str(e["l"])
        r = e["r"]
        if r["type"] == "neg":
            return ls + " - " + _paren(r["a"], 1)
        if is_num(r) and r["v"] < 0.0:
            neg_r = {}
            neg_r.set("type", "num")
            neg_r.set("v", -r["v"])
            return ls + " - " + to_str(neg_r)
        return ls + " + " + to_str(r)
    if t == "sub":
        r2 = e["r"]
        # x - (-2) should display as x + 2
        if is_num(r2) and r2["v"] < 0.0:
            pos_r = {}; pos_r.set("type","num"); pos_r.set("v", -r2["v"])
            return to_str(e["l"]) + " + " + to_str(pos_r)
        if r2["type"] == "neg":
            return to_str(e["l"]) + " + " + _paren(r2["a"], 1)
        return to_str(e["l"]) + " - " + _paren(r2, 2)
    if t == "mul":
        l = e["l"]
        r = e["r"]
        if is_neg_one(l):
            return "-" + _paren(r, 3)
        if is_num(l) and is_num(r):
            return to_str(l) + "*" + to_str(r)
        ls = _paren(l, 2)
        rs = _paren(r, 2)
        return ls + "*" + rs
    if t == "div":
        return _paren(e["l"], 2) + "/" + _paren(e["r"], 2)
    if t == "pow":
        b = e["b"]
        ex = e["e"]
        bs = _paren(b, 4)
        es = _paren(ex, 5)
        return bs + "^" + es
    if t == "fn":
        return e["n"] + "(" + to_str(e["a"]) + ")"
    return "?"

# ── Substitution / evaluation ─────────────────────────────────────────────────

func subs(e, scope):
    t = e["type"]
    if t == "num":
        return e
    if t == "var":
        if scope.has(e["n"]):
            v = scope[e["n"]]
            if type(v) == "map":
                return v
            return num(v * 1.0)
        return e
    if t == "neg":
        return simplify(sneg(subs(e["a"], scope)))
    if t == "add":
        return simplify(sadd(subs(e["l"], scope), subs(e["r"], scope)))
    if t == "sub":
        return simplify(ssub(subs(e["l"], scope), subs(e["r"], scope)))
    if t == "mul":
        return simplify(smul(subs(e["l"], scope), subs(e["r"], scope)))
    if t == "div":
        return simplify(sdiv(subs(e["l"], scope), subs(e["r"], scope)))
    if t == "pow":
        return simplify(spow(subs(e["b"], scope), subs(e["e"], scope)))
    if t == "fn":
        return simplify(sfn(e["n"], subs(e["a"], scope)))
    return e

func eval_num(e, scope):
    result = subs(e, scope)
    if is_num(result):
        return result["v"]
    return null

# ── Simplification ────────────────────────────────────────────────────────────

func simplify(e):
    t = e["type"]
    if t == "num":
        return e
    if t == "var":
        return e
    if t == "neg":
        a = simplify(e["a"])
        if is_num(a):
            return num(-a["v"])
        if a["type"] == "neg":
            return a["a"]
        e2 = {}
        e2.set("type", "neg")
        e2.set("a", a)
        return e2
    if t == "add":
        l = simplify(e["l"])
        r = simplify(e["r"])
        if is_num(l) and is_num(r):
            return num(l["v"] + r["v"])
        if is_zero(l):
            return r
        if is_zero(r):
            return l
        # x + (-x) = 0
        if to_str(l) == to_str(sneg(r)):
            return num(0)
        if to_str(r) == to_str(sneg(l)):
            return num(0)
        e2 = {}; e2.set("type","add"); e2.set("l",l); e2.set("r",r)
        return e2
    if t == "sub":
        l = simplify(e["l"])
        r = simplify(e["r"])
        if is_num(l) and is_num(r):
            return num(l["v"] - r["v"])
        if is_zero(r):
            return l
        if is_zero(l):
            return simplify(sneg(r))
        if to_str(l) == to_str(r):
            return num(0)
        e2 = {}; e2.set("type","sub"); e2.set("l",l); e2.set("r",r)
        return e2
    if t == "mul":
        l = simplify(e["l"])
        r = simplify(e["r"])
        if is_num(l) and is_num(r):
            return num(l["v"] * r["v"])
        if is_zero(l) or is_zero(r):
            return num(0)
        if is_one(l):
            return r
        if is_one(r):
            return l
        if is_neg_one(l):
            return simplify(sneg(r))
        if is_neg_one(r):
            return simplify(sneg(l))
        # Constant folding: a*(b*x) -> (a*b)*x  and  (a*x)*b -> (a*b)*x
        if is_num(l) and r["type"] == "mul" and is_num(r["l"]):
            return simplify(smul(num(l["v"] * r["l"]["v"]), r["r"]))
        if is_num(l) and r["type"] == "mul" and is_num(r["r"]):
            return simplify(smul(num(l["v"] * r["r"]["v"]), r["l"]))
        if is_num(r) and l["type"] == "mul" and is_num(l["l"]):
            return simplify(smul(num(r["v"] * l["l"]["v"]), l["r"]))
        if is_num(r) and l["type"] == "mul" and is_num(l["r"]):
            return simplify(smul(num(r["v"] * l["r"]["v"]), l["l"]))
        # x*x -> x^2
        if to_str(l) == to_str(r):
            return simplify(spow(l, num(2)))
        # Same-base power combination:  x^m * x^n -> x^(m+n)
        if l["type"] == "pow" and r["type"] == "pow" and is_num(l["e"]) and is_num(r["e"]) and to_str(l["b"]) == to_str(r["b"]):
            return simplify(spow(l["b"], num(l["e"]["v"] + r["e"]["v"])))
        # x^m * x -> x^(m+1)
        if l["type"] == "pow" and is_num(l["e"]) and to_str(l["b"]) == to_str(r):
            return simplify(spow(l["b"], num(l["e"]["v"] + 1.0)))
        # x * x^n -> x^(n+1)
        if r["type"] == "pow" and is_num(r["e"]) and to_str(r["b"]) == to_str(l):
            return simplify(spow(r["b"], num(r["e"]["v"] + 1.0)))
        # c * (f/c) -> f
        if is_num(l) and r["type"] == "div" and is_num(r["r"]) and l["v"] == r["r"]["v"]:
            return r["l"]
        # (f/c) * c -> f
        if is_num(r) and l["type"] == "div" and is_num(l["r"]) and r["v"] == l["r"]["v"]:
            return l["l"]
        e2 = {}; e2.set("type","mul"); e2.set("l",l); e2.set("r",r)
        return e2
    if t == "div":
        l = simplify(e["l"])
        r = simplify(e["r"])
        if is_num(l) and is_num(r) and r["v"] != 0.0:
            return num(l["v"] / r["v"])
        if is_zero(l):
            return num(0)
        if is_one(r):
            return l
        if to_str(l) == to_str(r):
            return num(1)
        # c * f / c → f   and   c * f / d → (c/d) * f when c,d numeric
        if is_num(r) and l["type"] == "mul" and is_num(l["l"]):
            ratio = l["l"]["v"] / r["v"]
            if ratio == 1.0:
                return l["r"]
            if toint(ratio) * 1.0 == ratio:
                return simplify(smul(num(ratio), l["r"]))
        e2 = {}; e2.set("type","div"); e2.set("l",l); e2.set("r",r)
        return e2
    if t == "pow":
        b = simplify(e["b"])
        ex = simplify(e["e"])
        if is_zero(ex):
            return num(1)
        if is_one(ex):
            return b
        if is_zero(b):
            return num(0)
        if is_one(b):
            return num(1)
        if is_num(b) and is_num(ex):
            return num(math.pow(b["v"], ex["v"]))
        e2 = {}; e2.set("type","pow"); e2.set("b",b); e2.set("e",ex)
        return e2
    if t == "fn":
        a = simplify(e["a"])
        nm = e["n"]
        if is_num(a):
            av = a["v"]
            if nm == "sin":
                return num(math.sin(av))
            if nm == "cos":
                return num(math.cos(av))
            if nm == "sqrt":
                return num(math.sqrt(av))
            if nm == "abs":
                return num(math.abs(av))
            if nm == "ln":
                if av > 0.0:
                    return num(math.log(av))
            if nm == "exp":
                return num(math.pow(2.718281828, av))
        e2 = {}; e2.set("type","fn"); e2.set("n",nm); e2.set("a",a)
        return e2
    return e

# ── Expansion ─────────────────────────────────────────────────────────────────
# Distributes multiplication over addition/subtraction.

func expand(e):
    t = e["type"]
    if t == "num" or t == "var":
        return e
    if t == "neg":
        return simplify(sneg(expand(e["a"])))
    if t == "add":
        return simplify(sadd(expand(e["l"]), expand(e["r"])))
    if t == "sub":
        return simplify(ssub(expand(e["l"]), expand(e["r"])))
    if t == "mul":
        l = expand(e["l"])
        r = expand(e["r"])
        # (a+b)*c → a*c + b*c
        if l["type"] == "add":
            return expand(sadd(smul(l["l"], r), smul(l["r"], r)))
        if l["type"] == "sub":
            return expand(ssub(smul(l["l"], r), smul(l["r"], r)))
        # a*(b+c) → a*b + a*c
        if r["type"] == "add":
            return expand(sadd(smul(l, r["l"]), smul(l, r["r"])))
        if r["type"] == "sub":
            return expand(ssub(smul(l, r["l"]), smul(l, r["r"])))
        return simplify(smul(l, r))
    if t == "div":
        return simplify(sdiv(expand(e["l"]), expand(e["r"])))
    if t == "pow":
        b = expand(e["b"])
        ex = e["e"]
        # (sum)^n for integer n >= 2: expand by repeated multiplication.
        # This is always correct (the mul-distribution path is sound) and
        # replaces the old ^2-only special cases, one of which had a sign
        # bug: (a-b)^2 was computed as a^2 - 2ab - b^2.
        if is_num(ex) and (b["type"] == "add" or b["type"] == "sub"):
            nv = ex["v"]
            ni = toint(nv)
            if ni * 1.0 == nv and ni >= 2 and ni <= 12:
                acc = b
                k = 1
                while k < ni:
                    acc = smul(acc, b)
                    k = k + 1
                return expand(acc)
        return simplify(spow(b, ex))
    if t == "fn":
        e2 = {}; e2.set("type","fn"); e2.set("n",e["n"]); e2.set("a",expand(e["a"]))
        return e2
    return e

# ── Differentiation ───────────────────────────────────────────────────────────

func diff(e, var_name):
    t = e["type"]
    if t == "num":
        return num(0)
    if t == "var":
        if e["n"] == var_name:
            return num(1)
        return num(0)
    if t == "neg":
        return simplify(sneg(diff(e["a"], var_name)))
    if t == "add":
        return simplify(sadd(diff(e["l"], var_name), diff(e["r"], var_name)))
    if t == "sub":
        return simplify(ssub(diff(e["l"], var_name), diff(e["r"], var_name)))
    if t == "mul":
        # Product rule: (fg)' = f'g + fg'
        f = e["l"]
        g = e["r"]
        df = diff(f, var_name)
        dg = diff(g, var_name)
        return simplify(sadd(smul(df, g), smul(f, dg)))
    if t == "div":
        # Quotient rule: (f/g)' = (f'g - fg') / g^2
        f = e["l"]
        g = e["r"]
        df = diff(f, var_name)
        dg = diff(g, var_name)
        return simplify(sdiv(ssub(smul(df, g), smul(f, dg)), spow(g, num(2))))
    if t == "pow":
        b = e["b"]
        ex = e["e"]
        # If exponent is constant: d/dx(b^n) = n * b^(n-1) * b'
        if is_num(ex):
            db = diff(b, var_name)
            n = ex["v"]
            return simplify(smul(smul(num(n), spow(b, num(n - 1.0))), db))
        # If base is constant: d/dx(a^f) = a^f * ln(a) * f'
        if is_num(b):
            df_val = diff(ex, var_name)
            ln_b = sfn("ln", b)
            return simplify(smul(smul(spow(b, ex), ln_b), df_val))
        # General: d/dx(f^g) — not implemented, return symbolic
        return sfn("D", e)
    if t == "fn":
        nm = e["n"]
        a = e["a"]
        da = diff(a, var_name)
        if nm == "sin":
            return simplify(smul(sfn("cos", a), da))
        if nm == "cos":
            return simplify(smul(sneg(sfn("sin", a)), da))
        if nm == "exp":
            return simplify(smul(sfn("exp", a), da))
        if nm == "ln":
            return simplify(smul(sdiv(num(1), a), da))
        if nm == "sqrt":
            return simplify(sdiv(da, smul(num(2), sfn("sqrt", a))))
        return sfn("D_" + nm, e)
    return num(0)

# ── Linear solver ─────────────────────────────────────────────────────────────
# Solves expr = 0 for var_name (linear expressions only).
# Returns the value as a symbolic expression, or null if not linear.

func _coeff_const(e, var_name):
    # Returns [coefficient_of_var, constant_term] for linear expr
    # Works for: a*x + b, a*x, x, number
    t = e["type"]
    if t == "num":
        return [num(0), e]
    if t == "var":
        if e["n"] == var_name:
            return [num(1), num(0)]
        return [num(0), e]
    if t == "neg":
        sub = _coeff_const(e["a"], var_name)
        return [simplify(sneg(sub[0])), simplify(sneg(sub[1]))]
    if t == "add":
        l = _coeff_const(e["l"], var_name)
        r = _coeff_const(e["r"], var_name)
        return [simplify(sadd(l[0], r[0])), simplify(sadd(l[1], r[1]))]
    if t == "sub":
        l = _coeff_const(e["l"], var_name)
        r = _coeff_const(e["r"], var_name)
        return [simplify(ssub(l[0], r[0])), simplify(ssub(l[1], r[1]))]
    if t == "mul":
        l = e["l"]
        r = e["r"]
        if is_num(l):
            sub = _coeff_const(r, var_name)
            return [simplify(smul(l, sub[0])), simplify(smul(l, sub[1]))]
        if is_num(r):
            sub = _coeff_const(l, var_name)
            return [simplify(smul(r, sub[0])), simplify(smul(r, sub[1]))]
        return null
    return null

func solve_linear(e, var_name):
    # Solve e = 0 for var_name
    simp = simplify(e)
    parts = _coeff_const(simp, var_name)
    if parts == null:
        return null
    coeff = parts[0]
    const = parts[1]
    if is_zero(coeff):
        return null
    # coeff * x + const = 0  =>  x = -const / coeff
    return simplify(sdiv(sneg(const), coeff))

# ── Polynomial utilities ──────────────────────────────────────────────────────

func degree(e, var_name):
    # Returns highest power of var_name in expression (simple cases)
    t = e["type"]
    if t == "num":
        return 0
    if t == "var":
        if e["n"] == var_name:
            return 1
        return 0
    if t == "add" or t == "sub":
        dl = degree(e["l"], var_name)
        dr = degree(e["r"], var_name)
        if dl > dr:
            return dl
        return dr
    if t == "mul":
        return degree(e["l"], var_name) + degree(e["r"], var_name)
    if t == "pow":
        if is_num(e["e"]):
            return degree(e["b"], var_name) * toint(e["e"]["v"])
    if t == "neg":
        return degree(e["a"], var_name)
    return 0

func contains_var(e, var_name):
    t = e["type"]
    if t == "num":
        return false
    if t == "var":
        return e["n"] == var_name
    if t == "neg":
        return contains_var(e["a"], var_name)
    if t == "fn":
        return contains_var(e["a"], var_name)
    if t == "pow":
        return contains_var(e["b"], var_name) or contains_var(e["e"], var_name)
    if t == "add" or t == "sub" or t == "mul" or t == "div":
        return contains_var(e["l"], var_name) or contains_var(e["r"], var_name)
    return false

# ── Like-term collection ──────────────────────────────────────────────────────

func flatten_add(e):
    t = e["type"]
    if t == "add":
        result = flatten_add(e["l"])
        for item in flatten_add(e["r"]):
            result.append(item)
        return result
    if t == "sub":
        result = flatten_add(e["l"])
        for item in flatten_add(e["r"]):
            result.append(simplify(sneg(item)))
        return result
    return [e]

func extract_coeff_power(term, var_name):
    # Returns [coefficient_expr, power_int] for term = coeff * var^power
    t = term["type"]
    if t == "num":
        return [term, 0]
    if t == "var":
        if term["n"] == var_name:
            return [num(1), 1]
        return [term, 0]
    if t == "pow":
        b = term["b"]
        ex = term["e"]
        if b["type"] == "var" and b["n"] == var_name and is_num(ex):
            return [num(1), toint(ex["v"])]
        return [term, 0]
    if t == "mul":
        l = term["l"]
        r = term["r"]
        if r["type"] == "var" and r["n"] == var_name:
            return [l, 1]
        if l["type"] == "var" and l["n"] == var_name:
            return [r, 1]
        if r["type"] == "pow" and r["b"]["type"] == "var" and r["b"]["n"] == var_name and is_num(r["e"]):
            return [l, toint(r["e"]["v"])]
        if l["type"] == "pow" and l["b"]["type"] == "var" and l["b"]["n"] == var_name and is_num(l["e"]):
            return [r, toint(l["e"]["v"])]
        return [term, 0]
    if t == "neg":
        inner = extract_coeff_power(term["a"], var_name)
        return [simplify(sneg(inner[0])), inner[1]]
    return [term, 0]

func collect(expr, var_name):
    simp = simplify(expand(expr))
    terms = flatten_add(simp)
    # Group coefficients by power
    power_sum = {}   # "power" -> sum of coefficients (expr)
    power_seen = []  # ordered list of unique powers (ints)
    for term in terms:
        cp = extract_coeff_power(simplify(term), var_name)
        coeff = cp[0]
        power = cp[1]
        pk = tostr(power)
        if power_sum.has(pk):
            power_sum[pk] = simplify(sadd(power_sum[pk], coeff))
        else:
            power_sum.set(pk, coeff)
            power_seen.append(power)
    # Find max power
    max_p = 0
    for p in power_seen:
        if p > max_p:
            max_p = p
    # Build result from highest to lowest power
    result = null
    p = max_p
    while p >= 0:
        pk = tostr(p)
        if power_sum.has(pk):
            coeff = simplify(power_sum[pk])
            if not is_zero(coeff):
                term = null
                if p == 0:
                    term = coeff
                if p == 1:
                    if is_one(coeff):
                        term = sym(var_name)
                    else:
                        term = simplify(smul(coeff, sym(var_name)))
                if p > 1:
                    if is_one(coeff):
                        term = spow(sym(var_name), num(p * 1.0))
                    else:
                        term = simplify(smul(coeff, spow(sym(var_name), num(p * 1.0))))
                if term != null:
                    if result == null:
                        result = term
                    else:
                        result = sadd(result, term)
        p = p - 1
    if result == null:
        return num(0)
    return result

func get_poly_coeffs(expr, var_name):
    # Returns dict: power_string -> coeff_expr for polynomial in var_name
    c = collect(expr, var_name)
    terms = flatten_add(c)
    coeffs = {}
    for term in terms:
        cp = extract_coeff_power(simplify(term), var_name)
        pk = tostr(cp[1])
        if coeffs.has(pk):
            coeffs[pk] = simplify(sadd(coeffs[pk], cp[0]))
        else:
            coeffs.set(pk, cp[0])
    return coeffs

# ── Factoring ─────────────────────────────────────────────────────────────────

func _gcd_int(a, b):
    av = toint(a)
    bv = toint(b)
    if av < 0: av = -av
    if bv < 0: bv = -bv
    while bv != 0:
        tmp = bv
        bv = av % bv
        av = tmp
    return av

func _is_perfect_square(n):
    if n < 0:
        return false
    sv = toint(math.sqrt(n * 1.0))
    return sv * sv == n

func factor(expr, var_name):
    simp = simplify(expr)
    coeffs = get_poly_coeffs(simp, var_name)
    deg = degree(simp, var_name)

    # Constant — already factored
    if deg == 0:
        return simp

    # Degree 1: ax + b — factor as a(x + b/a)
    if deg == 1:
        a = num(1)
        b2 = num(0)
        if coeffs.has("1"):
            a = coeffs["1"]
        if coeffs.has("0"):
            b2 = coeffs["0"]
        if is_one(a):
            return simp
        return simplify(smul(a, sadd(sym(var_name), simplify(sdiv(b2, a)))))

    # Degree 2: ax^2 + bx + c
    if deg == 2:
        a = num(1)
        b2 = num(0)
        c2 = num(0)
        if coeffs.has("2"): a = coeffs["2"]
        if coeffs.has("1"): b2 = coeffs["1"]
        if coeffs.has("0"): c2 = coeffs["0"]

        # Must be numeric to factor
        if is_num(a) and is_num(b2) and is_num(c2):
            av = a["v"]
            bv = b2["v"]
            cv = c2["v"]
            disc = bv * bv - 4.0 * av * cv

            # Difference of squares: ax^2 - c where b=0, disc perfect square
            if bv == 0.0 and disc >= 0.0 and _is_perfect_square(toint(disc)):
                sq = math.sqrt(disc)
                r1 = (-bv + sq) / (2.0 * av)
                r2 = (-bv - sq) / (2.0 * av)
                f1 = simplify(ssub(sym(var_name), num(r1)))
                f2 = simplify(ssub(sym(var_name), num(r2)))
                if is_one(a):
                    return simplify(smul(f1, f2))
                return simplify(smul(a, smul(f1, f2)))

            # General quadratic: check if discriminant is perfect square
            if disc >= 0.0:
                sq = math.sqrt(disc)
                sq_int = toint(sq)
                if sq_int * sq_int * 1.0 == disc:
                    # Rational roots
                    r1 = (-bv + sq) / (2.0 * av)
                    r2 = (-bv - sq) / (2.0 * av)
                    f1 = simplify(ssub(sym(var_name), num(r1)))
                    f2 = simplify(ssub(sym(var_name), num(r2)))
                    if is_one(a):
                        return simplify(smul(f1, f2))
                    return simplify(smul(a, smul(f1, f2)))
        # Try GCD of all coefficients as common factor — rebuild each term
        if is_num(a) and is_num(b2) and is_num(c2):
            av2 = toint(math.abs(a["v"]))
            bv2 = toint(math.abs(b2["v"]))
            cv2 = toint(math.abs(c2["v"]))
            g = _gcd_int(av2, _gcd_int(bv2, cv2))
            if g > 1:
                new_a = num(a["v"] / (g * 1.0))
                new_b = num(b2["v"] / (g * 1.0))
                new_c = num(c2["v"] / (g * 1.0))
                inner_q = null
                if not is_zero(new_a):
                    if is_one(new_a):
                        inner_q = spow(sym(var_name), num(2))
                    else:
                        inner_q = smul(new_a, spow(sym(var_name), num(2)))
                if not is_zero(new_b):
                    bterm = null
                    if is_one(new_b):
                        bterm = sym(var_name)
                    else:
                        bterm = smul(new_b, sym(var_name))
                    if inner_q == null:
                        inner_q = bterm
                    else:
                        inner_q = sadd(inner_q, bterm)
                if not is_zero(new_c):
                    if inner_q == null:
                        inner_q = new_c
                    else:
                        inner_q = sadd(inner_q, new_c)
                if inner_q != null:
                    return simplify(smul(num(g * 1.0), inner_q))
        return simp

    # Higher degree — try GCD extraction of all numeric coefficients
    all_int = true
    coeff_vals = []
    p2 = 0
    while p2 <= deg:
        pk = tostr(p2)
        if coeffs.has(pk):
            c3 = coeffs[pk]
            if not is_num(c3):
                all_int = false
            else:
                coeff_vals.append(toint(math.abs(c3["v"])))
        p2 = p2 + 1
    if all_int and len(coeff_vals) > 1:
        g2 = coeff_vals[0]
        for v in coeff_vals:
            g2 = _gcd_int(g2, v)
        if g2 > 1:
            # Rebuild with divided coefficients
            inner_expr = null
            p3 = deg
            while p3 >= 0:
                pk3 = tostr(p3)
                if coeffs.has(pk3):
                    c4 = coeffs[pk3]
                    if is_num(c4):
                        new_c = num(c4["v"] / (g2 * 1.0))
                        term4 = null
                        if p3 == 0:
                            term4 = new_c
                        if p3 == 1:
                            if is_one(new_c):
                                term4 = sym(var_name)
                            else:
                                term4 = simplify(smul(new_c, sym(var_name)))
                        if p3 > 1:
                            if is_one(new_c):
                                term4 = spow(sym(var_name), num(p3 * 1.0))
                            else:
                                term4 = simplify(smul(new_c, spow(sym(var_name), num(p3 * 1.0))))
                        if term4 != null:
                            if inner_expr == null:
                                inner_expr = term4
                            else:
                                inner_expr = sadd(inner_expr, term4)
                p3 = p3 - 1
            if inner_expr != null:
                return simplify(smul(num(g2 * 1.0), inner_expr))
    return simp

# ── Integration (antiderivatives) ─────────────────────────────────────────────

func integrate(e, var_name):
    # Indefinite integral of e with respect to var_name (no +C)
    simp = simplify(e)
    t = simp["type"]

    if t == "num":
        return simplify(smul(simp, sym(var_name)))

    if t == "var":
        if simp["n"] == var_name:
            return simplify(sdiv(spow(sym(var_name), num(2)), num(2)))
        return simplify(smul(simp, sym(var_name)))

    if t == "neg":
        inner = integrate(simp["a"], var_name)
        if inner == null: return null
        return simplify(sneg(inner))

    if t == "add":
        il = integrate(simp["l"], var_name)
        ir = integrate(simp["r"], var_name)
        if il == null or ir == null: return null
        return simplify(sadd(il, ir))

    if t == "sub":
        il = integrate(simp["l"], var_name)
        ir = integrate(simp["r"], var_name)
        if il == null or ir == null: return null
        return simplify(ssub(il, ir))

    if t == "mul":
        l = simp["l"]
        r = simp["r"]
        # Constant * f(x)
        if not contains_var(l, var_name):
            inner = integrate(r, var_name)
            if inner == null: return null
            return simplify(smul(l, inner))
        if not contains_var(r, var_name):
            inner = integrate(l, var_name)
            if inner == null: return null
            return simplify(smul(r, inner))
        return null

    if t == "div":
        l = simp["l"]
        r = simp["r"]
        # 1/x or c/x → ln(x) or c*ln(x)
        if r["type"] == "var" and r["n"] == var_name:
            if is_one(l):
                return sfn("ln", sym(var_name))
            if not contains_var(l, var_name):
                return simplify(smul(l, sfn("ln", sym(var_name))))
        # f / constant → integrate(f) / constant
        if is_num(r) and not is_zero(r):
            inner = integrate(l, var_name)
            if inner == null: return null
            return simplify(sdiv(inner, r))
        return null

    if t == "pow":
        b = simp["b"]
        ex = simp["e"]
        # x^n → x^(n+1) / (n+1)
        if b["type"] == "var" and b["n"] == var_name and is_num(ex):
            n2 = ex["v"]
            if n2 == -1.0:
                return sfn("ln", sym(var_name))
            # Simplify c * x^n where c = 1/(n+1) → just x^(n+1)/(n+1) as fraction
            new_exp = num(n2 + 1.0)
            denom = num(n2 + 1.0)
            return simplify(sdiv(spow(sym(var_name), new_exp), denom))
        # a^x → a^x / ln(a)  (a constant)
        if is_num(b) and b["v"] > 0.0 and ex["type"] == "var" and ex["n"] == var_name:
            return simplify(sdiv(spow(b, sym(var_name)), sfn("ln", b)))
        # constant^constant
        if not contains_var(b, var_name) and not contains_var(ex, var_name):
            return simplify(smul(simp, sym(var_name)))
        return null

    if t == "fn":
        nm = simp["n"]
        a = simp["a"]
        # Simple argument = var
        if a["type"] == "var" and a["n"] == var_name:
            if nm == "sin":
                return simplify(sneg(sfn("cos", sym(var_name))))
            if nm == "cos":
                return sfn("sin", sym(var_name))
            if nm == "exp":
                return sfn("exp", sym(var_name))
            if nm == "ln":
                return simplify(ssub(smul(sym(var_name), sfn("ln", sym(var_name))), sym(var_name)))
            if nm == "sqrt":
                return simplify(smul(sdiv(num(2), num(3)), spow(sym(var_name), num(1.5))))
        # Argument = c * var (linear substitution)
        if a["type"] == "mul" and is_num(a["l"]) and a["r"]["type"] == "var" and a["r"]["n"] == var_name:
            c3 = a["l"]
            if nm == "sin":
                return simplify(sneg(sdiv(sfn("cos", a), c3)))
            if nm == "cos":
                return simplify(sdiv(sfn("sin", a), c3))
            if nm == "exp":
                return simplify(sdiv(sfn("exp", a), c3))
        return null

    return null

func definite_integral(e, var_name, lo, hi):
    # Compute definite integral from lo to hi numerically
    # Uses antiderivative if available, else null
    anti = integrate(e, var_name)
    if anti == null:
        return null
    scope_hi = {}
    scope_hi.set(var_name, hi)
    scope_lo = {}
    scope_lo.set(var_name, lo)
    val_hi = subs(anti, scope_hi)
    val_lo = subs(anti, scope_lo)
    if is_num(val_hi) and is_num(val_lo):
        return num(val_hi["v"] - val_lo["v"])
    return simplify(ssub(val_hi, val_lo))
