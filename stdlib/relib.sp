# stdlib/regex.sp -- Basic regex for SPECTRA
# Supports: . * + ? ^ $ [abc] [^abc] \d \w \s
# Does NOT support: lookahead, groups, backreferences, {n,m}
#
# match(pattern, text)         -> true/false (anchored from start)
# search(pattern, text)        -> first match position or -1
# find_first(pattern, text)    -> matched substring or null
# find_all(pattern, text)      -> list of matched substrings
# test(pattern, text)          -> true if pattern found anywhere

# ── Character class helpers ───────────────────────────────────────────────────
func _is_digit(c):
    return c >= "0" and c <= "9"

func _is_alpha(c):
    return (c >= "a" and c <= "z") or (c >= "A" and c <= "Z")

func _is_word(c):
    return _is_alpha(c) or _is_digit(c) or c == "_"

func _is_space(c):
    return c == " " or c == "\t" or c == "\n" or c == "\r"

# ── Pattern token types ───────────────────────────────────────────────────────
# Each token: [type, value]
# type: "lit"=literal, "dot"=any, "cls"=class, "ncls"=negated class,
#       "dgt"=\d, "wrd"=\w, "spc"=\s, "ndgt"=\D, "nwrd"=\W, "nspc"=\S
# quantifier: "none", "star", "plus", "qmark"

func _parse_class(pattern, start):
    # Parse [...] returning [chars_list, is_negated, end_pos]
    n = len(pattern)
    pos = start
    negated = false
    if pos < n and pattern.sub(pos, pos+1) == "^":
        negated = true
        pos = pos + 1
    chars = []
    while pos < n:
        c = pattern.sub(pos, pos+1)
        if c == "]":
            pos = pos + 1
            break
        # Range like a-z
        if pos + 2 < n and pattern.sub(pos+1, pos+2) == "-" and pattern.sub(pos+2, pos+3) != "]":
            lo = c
            hi = pattern.sub(pos+2, pos+3)
            chars.append(["range", lo, hi])
            pos = pos + 3
        else:
            chars.append(["char", c, ""])
            pos = pos + 1
    return [chars, negated, pos]

func _match_class(chars, negated, c):
    found = false
    i = 0
    while i < len(chars):
        entry = chars[i]
        if entry[0] == "range":
            if c >= entry[1] and c <= entry[2]:
                found = true
        if entry[0] == "char":
            if c == entry[1]:
                found = true
        i = i + 1
    if negated:
        return not found
    return found

func _parse_tokens(pattern):
    tokens = []
    n = len(pattern)
    pos = 0
    while pos < n:
        c = pattern.sub(pos, pos+1)
        token = null
        if c == ".":
            token = ["dot", ""]
            pos = pos + 1
        else:
            if c == "\\" and pos + 1 < n:
                nc = pattern.sub(pos+1, pos+2)
                pos = pos + 2
                if nc == "d":
                    token = ["dgt", ""]
                if nc == "D":
                    token = ["ndgt", ""]
                if nc == "w":
                    token = ["wrd", ""]
                if nc == "W":
                    token = ["nwrd", ""]
                if nc == "s":
                    token = ["spc", ""]
                if nc == "S":
                    token = ["nspc", ""]
                if token == null:
                    token = ["lit", nc]
            else:
                if c == "[":
                    res = _parse_class(pattern, pos + 1)
                    token = ["cls", res[0], res[1]]
                    pos = res[2]
                else:
                    if c == "^":
                        token = ["anchor_start", ""]
                        pos = pos + 1
                    else:
                        if c == "$":
                            token = ["anchor_end", ""]
                            pos = pos + 1
                        else:
                            token = ["lit", c]
                            pos = pos + 1
        # Check for quantifier
        quant = "none"
        if pos < n:
            q = pattern.sub(pos, pos+1)
            if q == "*":
                quant = "star"
                pos = pos + 1
            if q == "+":
                quant = "plus"
                pos = pos + 1
            if q == "?":
                quant = "qmark"
                pos = pos + 1
        if token != null:
            tokens.append([token, quant])
    return tokens

func _match_one(token, c):
    t = token[0]
    if t == "lit":
        return c == token[1]
    if t == "dot":
        return c != "\n"
    if t == "dgt":
        return _is_digit(c)
    if t == "ndgt":
        return not _is_digit(c)
    if t == "wrd":
        return _is_word(c)
    if t == "nwrd":
        return not _is_word(c)
    if t == "spc":
        return _is_space(c)
    if t == "nspc":
        return not _is_space(c)
    if t == "cls":
        return _match_class(token[1], token[2], c)
    return false

func _match_here(tokens, ti, text, si):
    # Try to match tokens[ti:] against text[si:]
    # Returns new si if matched, -1 if not
    n_tok = len(tokens)
    n_txt = len(text)
    while ti < n_tok:
        entry = tokens[ti]
        token = entry[0]
        quant = entry[1]
        t = token[0]
        if t == "anchor_start":
            if si != 0:
                return -1
            ti = ti + 1
            continue
        if t == "anchor_end":
            if si != n_txt:
                return -1
            ti = ti + 1
            continue
        if quant == "none":
            if si >= n_txt:
                return -1
            c = text.sub(si, si+1)
            if not _match_one(token, c):
                return -1
            si = si + 1
            ti = ti + 1
        else:
            if quant == "star" or quant == "plus":
                # Greedy: consume as many as possible, then try rest
                count = 0
                while si + count < n_txt:
                    c = text.sub(si + count, si + count + 1)
                    if not _match_one(token, c):
                        break
                    count = count + 1
                if quant == "plus" and count == 0:
                    return -1
                # Try from max down to min
                k = count
                while k >= 0:
                    if quant == "plus" and k == 0:
                        k = k - 1
                        continue
                    result = _match_here(tokens, ti + 1, text, si + k)
                    if result >= 0:
                        return result
                    k = k - 1
                return -1
            if quant == "qmark":
                # Try with one char, then without
                if si < n_txt:
                    c = text.sub(si, si+1)
                    if _match_one(token, c):
                        result = _match_here(tokens, ti + 1, text, si + 1)
                        if result >= 0:
                            return result
                result2 = _match_here(tokens, ti + 1, text, si)
                return result2
    return si

func _compile(pattern):
    return _parse_tokens(pattern)

func re_match(pattern, text):
    tokens = _compile(pattern)
    result = _match_here(tokens, 0, text, 0)
    return result == len(text) or result >= 0

func re_search(pattern, text):
    tokens = _compile(pattern)
    n = len(text)
    i = 0
    while i <= n:
        result = _match_here(tokens, 0, text, i)
        if result >= 0:
            return i
        i = i + 1
    return -1

func re_find_first(pattern, text):
    tokens = _compile(pattern)
    n = len(text)
    i = 0
    while i <= n:
        result = _match_here(tokens, 0, text, i)
        if result >= 0:
            return text.sub(i, result)
        i = i + 1
    return null

func re_find_all(pattern, text):
    tokens = _compile(pattern)
    n = len(text)
    matches = []
    i = 0
    while i <= n:
        result = _match_here(tokens, 0, text, i)
        if result >= 0:
            if result > i:
                matches.append(text.sub(i, result))
                i = result
            else:
                i = i + 1
        else:
            i = i + 1
    return matches

func re_test(pattern, text):
    return re_search(pattern, text) >= 0
