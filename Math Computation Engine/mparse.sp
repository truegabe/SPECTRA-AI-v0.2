# mparse.sp -- Math expression parser for the Math Computation Engine
#
# Turns a string like "x^2 + 3x + 2" into a symmath-compatible expression
# tree (plain dicts).  Import-free on purpose: it builds the same dict
# structure symmath uses, so the engine can import both without a
# diamond-import crash.
#
# Grammar (recursive descent, precedence climbing):
#   equation := expr ('=' expr)?
#   expr     := term (('+' | '-') term)*
#   term     := unary (('*' | '/') unary | IMPLICIT unary)*
#   unary    := '-' unary | power
#   power    := atom ('^' unary)?            (right associative)
#   atom     := number
#             | ident '(' expr ')'           (function call)
#             | ident                        (variable)
#             | '(' expr ')'
#
# Implicit multiplication: 3x -> 3*x, 2(x+1) -> 2*(x+1), x y -> x*y
# (only when the next token is a number, identifier, or '(' -- never '-')
#
# API:
#   parse(str)          -> expr tree, or {"type":"err","msg":...}
#   parse_equation(str) -> {"expr": lhs-minus-rhs, "is_eq": bool, "err": ...}
#   node_to_str(e)      -> debug string of a parsed tree

# -- Node builders (match symmath's dict structure exactly) --------------------

func _num(v):
    e = {}
    e.set("type", "num")
    e.set("v", v * 1.0)
    return e

func _var(nm):
    e = {}
    e.set("type", "var")
    e.set("n", nm)
    return e

func _bin(t, l, r):
    e = {}
    e.set("type", t)
    e.set("l", l)
    e.set("r", r)
    return e

func _pw(b, ex):
    e = {}
    e.set("type", "pow")
    e.set("b", b)
    e.set("e", ex)
    return e

func _neg(a):
    e = {}
    e.set("type", "neg")
    e.set("a", a)
    return e

func _fn(nm, a):
    e = {}
    e.set("type", "fn")
    e.set("n", nm)
    e.set("a", a)
    return e

func _err(msg):
    e = {}
    e.set("type", "err")
    e.set("msg", msg)
    return e

func is_err(e):
    return e["type"] == "err"

# -- Character class helpers ---------------------------------------------------

func _is_digit(c):
    return c >= "0" and c <= "9"

func _is_alpha(c):
    return (c >= "a" and c <= "z") or (c >= "A" and c <= "Z") or c == "_"

func _is_alnum(c):
    return _is_digit(c) or _is_alpha(c)

# -- Tokenizer -----------------------------------------------------------------
# Each token is a dict: {"k": "num"|"id"|"op", "v": value}

func tokenize(s):
    toks = []
    i = 0
    n = len(s)
    while i < n:
        c = s.sub(i, i + 1)
        # whitespace
        if c == " " or c == "\t" or c == "\n" or c == "\r":
            i = i + 1
            continue
        # number (digits with optional single dot)
        if _is_digit(c) or c == ".":
            numstr = ""
            while i < n:
                ch = s.sub(i, i + 1)
                if _is_digit(ch) or ch == ".":
                    numstr = numstr + ch
                    i = i + 1
                else:
                    break
            t = {}
            t.set("k", "num")
            t.set("v", tofloat(numstr))
            toks.append(t)
            continue
        # identifier (letters/underscore, then alnum)
        if _is_alpha(c):
            idstr = ""
            while i < n:
                ch = s.sub(i, i + 1)
                if _is_alnum(ch):
                    idstr = idstr + ch
                    i = i + 1
                else:
                    break
            t = {}
            t.set("k", "id")
            t.set("v", idstr)
            toks.append(t)
            continue
        # operators and parens
        if c == "+" or c == "-" or c == "*" or c == "/" or c == "^" or c == "(" or c == ")" or c == "=":
            t = {}
            t.set("k", "op")
            t.set("v", c)
            toks.append(t)
            i = i + 1
            continue
        # unknown char -> skip silently
        i = i + 1
    return toks

# -- Parser state (module-level, reset per parse) ------------------------------

_P_TOKS = []
_P_POS  = 0
_P_ERR  = ""

func _peek():
    if _P_POS < len(_P_TOKS):
        return _P_TOKS[_P_POS]
    return null

func _advance():
    t = _peek()
    _P_POS = _P_POS + 1
    return t

func _peek_is_op(v):
    t = _peek()
    if t == null:
        return false
    return t["k"] == "op" and t["v"] == v

# -- Recursive descent ---------------------------------------------------------

func _parse_expr():
    left = _parse_term()
    if is_err(left):
        return left
    while _peek_is_op("+") or _peek_is_op("-"):
        op = _advance()["v"]
        right = _parse_term()
        if is_err(right):
            return right
        if op == "+":
            left = _bin("add", left, right)
        else:
            left = _bin("sub", left, right)
    return left

func _starts_factor():
    # True if the next token can begin a factor (for implicit multiplication).
    # Numbers, identifiers, and '(' qualify.  Operators do not.
    t = _peek()
    if t == null:
        return false
    if t["k"] == "num" or t["k"] == "id":
        return true
    if t["k"] == "op" and t["v"] == "(":
        return true
    return false

func _parse_term():
    left = _parse_unary()
    if is_err(left):
        return left
    while true:
        if _peek_is_op("*") or _peek_is_op("/"):
            op = _advance()["v"]
            right = _parse_unary()
            if is_err(right):
                return right
            if op == "*":
                left = _bin("mul", left, right)
            else:
                left = _bin("div", left, right)
        elif _starts_factor():
            # implicit multiplication: 3x, 2(x+1), x y
            right = _parse_unary()
            if is_err(right):
                return right
            left = _bin("mul", left, right)
        else:
            break
    return left

func _parse_unary():
    if _peek_is_op("-"):
        _advance()
        inner = _parse_unary()
        if is_err(inner):
            return inner
        return _neg(inner)
    if _peek_is_op("+"):
        _advance()
        return _parse_unary()
    return _parse_power()

func _parse_power():
    base = _parse_atom()
    if is_err(base):
        return base
    if _peek_is_op("^"):
        _advance()
        # exponent: right-associative, allows unary minus (x^-2)
        exp = _parse_unary()
        if is_err(exp):
            return exp
        return _pw(base, exp)
    return base

func _parse_atom():
    t = _peek()
    if t == null:
        return _err("unexpected end of input")
    if t["k"] == "num":
        _advance()
        return _num(t["v"])
    if t["k"] == "id":
        _advance()
        name = t["v"]
        # function call?  ident '(' expr ')'
        if _peek_is_op("("):
            _advance()                 # consume '('
            arg = _parse_expr()
            if is_err(arg):
                return arg
            if not _peek_is_op(")"):
                return _err("missing ')' after function argument")
            _advance()                 # consume ')'
            return _fn(name, arg)
        return _var(name)
    if t["k"] == "op" and t["v"] == "(":
        _advance()                     # consume '('
        inner = _parse_expr()
        if is_err(inner):
            return inner
        if not _peek_is_op(")"):
            return _err("missing ')'")
        _advance()                     # consume ')'
        return inner
    return _err("unexpected token: " + tostr(t["v"]))

# -- Public API ----------------------------------------------------------------

func parse(s):
    _P_TOKS = tokenize(s)
    _P_POS = 0
    if len(_P_TOKS) == 0:
        return _err("empty expression")
    result = _parse_expr()
    if is_err(result):
        return result
    # leftover tokens = syntax error
    if _P_POS < len(_P_TOKS):
        return _err("unexpected trailing input near token " + tostr(_P_POS))
    return result

func parse_equation(s):
    # Split on a single '=' at the top level (the tokenizer makes '=' an op).
    # Returns {"expr": lhs - rhs, "is_eq": bool, "ok": bool, "msg": ...}
    out = {}
    eq_idx = s.find("=")
    if eq_idx < 0:
        e = parse(s)
        if is_err(e):
            out.set("ok", false)
            out.set("msg", e["msg"])
            return out
        out.set("ok", true)
        out.set("is_eq", false)
        out.set("expr", e)
        return out
    lhs_str = s.sub(0, eq_idx)
    rhs_str = s.sub(eq_idx + 1)
    lhs = parse(lhs_str)
    if is_err(lhs):
        out.set("ok", false)
        out.set("msg", "left side: " + lhs["msg"])
        return out
    rhs = parse(rhs_str)
    if is_err(rhs):
        out.set("ok", false)
        out.set("msg", "right side: " + rhs["msg"])
        return out
    out.set("ok", true)
    out.set("is_eq", true)
    out.set("expr", _bin("sub", lhs, rhs))   # lhs = rhs  ->  lhs - rhs = 0
    return out

# -- Debug printer (independent of symmath) ------------------------------------

func node_to_str(e):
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
        return "-(" + node_to_str(e["a"]) + ")"
    if t == "add":
        return "(" + node_to_str(e["l"]) + " + " + node_to_str(e["r"]) + ")"
    if t == "sub":
        return "(" + node_to_str(e["l"]) + " - " + node_to_str(e["r"]) + ")"
    if t == "mul":
        return "(" + node_to_str(e["l"]) + " * " + node_to_str(e["r"]) + ")"
    if t == "div":
        return "(" + node_to_str(e["l"]) + " / " + node_to_str(e["r"]) + ")"
    if t == "pow":
        return "(" + node_to_str(e["b"]) + " ^ " + node_to_str(e["e"]) + ")"
    if t == "fn":
        return e["n"] + "(" + node_to_str(e["a"]) + ")"
    if t == "err":
        return "ERR(" + e["msg"] + ")"
    return "?"
