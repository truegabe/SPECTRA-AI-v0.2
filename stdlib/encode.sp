# stdlib/encode.sp -- URL and HTML encoding for SPECTRA
# url_encode(s)       -> percent-encode for URLs
# url_decode(s)       -> decode percent-encoded string
# html_escape(s)      -> escape &, <, >, ", '
# html_unescape(s)    -> unescape HTML entities
# query_string(dict, keys) -> key=val&key=val from dict

func _byte_val(c):
    _P = " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~"
    if c == "\n": return 10
    if c == "\r": return 13
    if c == "\t": return 9
    pos = _P.find(c)
    if pos >= 0:
        return pos + 32
    return 0

func _hex2(n):
    _H = "0123456789ABCDEF"
    hi = toint(n / 16)
    lo = n % 16
    return _H.sub(hi, hi+1) + _H.sub(lo, lo+1)

func _hex_val(c):
    _H = "0123456789abcdef"
    pos = _H.find(c.lower())
    return pos

func url_encode(s):
    # Safe chars: A-Z a-z 0-9 - _ . ~
    result = ""
    i = 0
    while i < len(s):
        c = s.sub(i, i+1)
        lo = c.lower()
        is_safe = (lo >= "a" and lo <= "z") or (c >= "0" and c <= "9") or c == "-" or c == "_" or c == "." or c == "~"
        if is_safe:
            result = result + c
        else:
            if c == " ":
                result = result + "+"
            else:
                bv = _byte_val(c)
                result = result + "%" + _hex2(bv)
        i = i + 1
    return result

func url_decode(s):
    result = ""
    i = 0
    while i < len(s):
        c = s.sub(i, i+1)
        if c == "+":
            result = result + " "
            i = i + 1
        else:
            if c == "%" and i + 2 < len(s):
                h1 = _hex_val(s.sub(i+1, i+2))
                h2 = _hex_val(s.sub(i+2, i+3))
                if h1 >= 0 and h2 >= 0:
                    code = h1 * 16 + h2
                    # Convert code back to char
                    _P = " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~"
                    if code >= 32 and code <= 126:
                        result = result + _P.sub(code - 32, code - 31)
                    i = i + 3
                else:
                    result = result + c
                    i = i + 1
            else:
                result = result + c
                i = i + 1
    return result

func html_escape(s):
    result = s.replace("&", "&amp;")
    result = result.replace("<", "&lt;")
    result = result.replace(">", "&gt;")
    result = result.replace("\"", "&quot;")
    result = result.replace("'", "&#39;")
    return result

func html_unescape(s):
    result = s.replace("&amp;", "&")
    result = result.replace("&lt;", "<")
    result = result.replace("&gt;", ">")
    result = result.replace("&quot;", "\"")
    result = result.replace("&#39;", "'")
    result = result.replace("&apos;", "'")
    result = result.replace("&nbsp;", " ")
    return result

func query_string(d, keys):
    parts = []
    for key in keys:
        k = tostr(key)
        if d.has(k):
            v = tostr(d[k])
            parts.append(url_encode(k) + "=" + url_encode(v))
    result = parts[0]
    i = 1
    while i < len(parts):
        result = result + "&" + parts[i]
        i = i + 1
    return result

func parse_query_string(s):
    result = {}
    keys = []
    pairs = s.split("&")
    for pair in pairs:
        eq = pair.find("=")
        if eq >= 0:
            k = url_decode(pair.sub(0, eq))
            v = url_decode(pair.sub(eq + 1))
            result.set(k, v)
            keys.append(k)
    out = {}
    out.set("_data", result)
    out.set("_keys", keys)
    return out

func qget(q, key):
    d = q["_data"]
    if d.has(key):
        return d[key]
    return null
