# stdlib/eval_expr.sp -- Expression evaluator for SPECTRA
# Evaluates arithmetic/logical expressions given as strings.
# Supports: +, -, *, /, %, ==, !=, <, >, <=, >=, and, or, not
# Numbers (int/float), strings ("..."), true, false, null
# Variable lookup via a scope dict.
#
# Usage:
#   import eval_expr as ev
#   result = ev.eval_expr("2 + 3 * 4", {})          -> 14
#   result = ev.eval_expr("x * 2", {"x": 5})         -> 10
#   result = ev.eval_expr("\"hello\" + \" world\"", {}) -> "hello world"

# ── Tokenizer ─────────────────────────────────────────────────────────────────
func _ev_tokenize(expr):
    tokens = []
    n = len(expr)
    i = 0
    while i < n:
        c = expr.sub(i, i+1)
        # Skip whitespace
        if c == " " or c == "\t":
            i = i + 1
            continue
        # String literal
        if c == "\"":
            s = ""
            i = i + 1
            while i < n:
                ch = expr.sub(i, i+1)
                if ch == "\"":
                    i = i + 1
                    break
                s = s + ch
                i = i + 1
            tokens.append(["str", s])
            continue
        # Number
        if (c >= "0" and c <= "9") or (c == "-" and len(tokens) == 0):
            num = c
            i = i + 1
            has_dot = false
            while i < n:
                ch = expr.sub(i, i+1)
                if ch >= "0" and ch <= "9":
                    num = num + ch
                    i = i + 1
                else:
                    if ch == "." and not has_dot:
                        num = num + ch
                        has_dot = true
                        i = i + 1
                    else:
                        break
            if has_dot:
                tokens.append(["float", tofloat(num)])
            else:
                tokens.append(["int", toint(num)])
            continue
        # Two-char operators
        if i + 1 < n:
            two = expr.sub(i, i+2)
            if two == "==" or two == "!=" or two == "<=" or two == ">=" or two == "**":
                tokens.append(["op", two])
                i = i + 2
                continue
        # Single-char operators and parens
        if c == "+" or c == "-" or c == "*" or c == "/" or c == "%" or c == "<" or c == ">" or c == "(" or c == ")" or c == ",":
            tokens.append(["op", c])
            i = i + 1
            continue
        # Identifiers and keywords
        if (c >= "a" and c <= "z") or (c >= "A" and c <= "Z") or c == "_":
            word = c
            i = i + 1
            while i < n:
                ch = expr.sub(i, i+1)
                ok = (ch >= "a" and ch <= "z") or (ch >= "A" and ch <= "Z") or (ch >= "0" and ch <= "9") or ch == "_"
                if not ok:
                    break
                word = word + ch
                i = i + 1
            if word == "true":
                tokens.append(["bool", true])
            else:
                if word == "false":
                    tokens.append(["bool", false])
                else:
                    if word == "null":
                        tokens.append(["null", null])
                    else:
                        if word == "and":
                            tokens.append(["op", "and"])
                        else:
                            if word == "or":
                                tokens.append(["op", "or"])
                            else:
                                if word == "not":
                                    tokens.append(["op", "not"])
                                else:
                                    tokens.append(["id", word])
            continue
        i = i + 1
    return tokens

# ── Recursive descent parser/evaluator ───────────────────────────────────────
# State: [tokens, pos]

func _ev_cur(state):
    tokens = state[0]
    pos = state[1]
    if pos >= len(tokens):
        return null
    return tokens[pos]

func _ev_advance(state):
    state[1] = state[1] + 1

func _ev_primary(state, scope):
    tok = _ev_cur(state)
    if tok == null:
        return null
    t = tok[0]
    v = tok[1]
    if t == "int" or t == "float" or t == "str" or t == "bool":
        _ev_advance(state)
        return v
    if t == "null":
        _ev_advance(state)
        return null
    if t == "id":
        _ev_advance(state)
        if scope.has(v):
            return scope[v]
        return null
    if t == "op" and v == "(":
        _ev_advance(state)
        val = _ev_or(state, scope)
        # consume )
        ct = _ev_cur(state)
        if ct != null and ct[0] == "op" and ct[1] == ")":
            _ev_advance(state)
        return val
    if t == "op" and v == "not":
        _ev_advance(state)
        val = _ev_primary(state, scope)
        return not val
    if t == "op" and v == "-":
        _ev_advance(state)
        val = _ev_primary(state, scope)
        return val * -1
    return null

func _ev_mul(state, scope):
    left = _ev_primary(state, scope)
    done = false
    while not done:
        tok = _ev_cur(state)
        if tok == null:
            done = true
        else:
            op = tok[1]
            if tok[0] == "op" and (op == "*" or op == "/" or op == "%"):
                _ev_advance(state)
                right = _ev_primary(state, scope)
                if op == "*":
                    left = left * right
                if op == "/":
                    left = left / right
                if op == "%":
                    left = left % right
            else:
                done = true
    return left

func _ev_add(state, scope):
    left = _ev_mul(state, scope)
    done = false
    while not done:
        tok = _ev_cur(state)
        if tok == null:
            done = true
        else:
            op = tok[1]
            if tok[0] == "op" and (op == "+" or op == "-"):
                _ev_advance(state)
                right = _ev_mul(state, scope)
                if op == "+":
                    left = left + right
                if op == "-":
                    left = left - right
            else:
                done = true
    return left

func _ev_cmp(state, scope):
    left = _ev_add(state, scope)
    tok = _ev_cur(state)
    if tok == null:
        return left
    op = tok[1]
    if tok[0] == "op" and (op == "==" or op == "!=" or op == "<" or op == ">" or op == "<=" or op == ">="):
        _ev_advance(state)
        right = _ev_add(state, scope)
        if op == "==":
            return left == right
        if op == "!=":
            return left != right
        if op == "<":
            return left < right
        if op == ">":
            return left > right
        if op == "<=":
            return left <= right
        if op == ">=":
            return left >= right
    return left

func _ev_and(state, scope):
    left = _ev_cmp(state, scope)
    done = false
    while not done:
        tok = _ev_cur(state)
        if tok != null and tok[0] == "op" and tok[1] == "and":
            _ev_advance(state)
            right = _ev_cmp(state, scope)
            left = left and right
        else:
            done = true
    return left

func _ev_or(state, scope):
    left = _ev_and(state, scope)
    done = false
    while not done:
        tok = _ev_cur(state)
        if tok != null and tok[0] == "op" and tok[1] == "or":
            _ev_advance(state)
            right = _ev_and(state, scope)
            left = left or right
        else:
            done = true
    return left

func eval_expr(expr, scope):
    tokens = _ev_tokenize(expr)
    state = [tokens, 0]
    return _ev_or(state, scope)
