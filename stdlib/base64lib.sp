# stdlib/base64lib.sp -- Base64 encoding/decoding for SPECTRA
# bytes.base64_encode is missing from SPECTRA. Pure implementation.
import bytes

_B64_CHARS = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"

func _b64_char(n):
    return _B64_CHARS.sub(n, n+1)

func _b64_val(c):
    pos = _B64_CHARS.find(c)
    return pos

func encode(data):
    # data: bytes object or string
    s = ""
    if type(data) == "str":
        s = data
    else:
        s = bytes.to_str(data)
    n = len(s)
    result = ""
    i = 0
    while i < n:
        b0 = bytes.to_str(bytes.from_str(s.sub(i, i+1)))
        # Get byte values via charutil lookup
        c0 = s.sub(i, i+1)
        v0 = _byte_val(c0)
        v1 = 0
        v2 = 0
        if i + 1 < n:
            v1 = _byte_val(s.sub(i+1, i+2))
        if i + 2 < n:
            v2 = _byte_val(s.sub(i+2, i+3))
        e0 = toint(v0 / 4)
        e1 = ((v0 % 4) * 16) + toint(v1 / 16)
        e2 = ((v1 % 16) * 4) + toint(v2 / 64)
        e3 = v2 % 64
        result = result + _b64_char(e0) + _b64_char(e1)
        if i + 1 < n:
            result = result + _b64_char(e2)
        else:
            result = result + "="
        if i + 2 < n:
            result = result + _b64_char(e3)
        else:
            result = result + "="
        i = i + 3
    return result

func _byte_val(c):
    # ASCII code of single character
    _PRINTABLE = " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~"
    if c == "\n":
        return 10
    if c == "\r":
        return 13
    if c == "\t":
        return 9
    pos = _PRINTABLE.find(c)
    if pos >= 0:
        return pos + 32
    return 0

func decode(s):
    # Remove padding and whitespace
    clean = ""
    for c in s.split(""):
        if c != "=" and c != " " and c != "\n" and c != "\r":
            clean = clean + c
    n = len(clean)
    result = ""
    i = 0
    while i + 1 < n:
        v0 = _b64_val(clean.sub(i, i+1))
        v1 = _b64_val(clean.sub(i+1, i+2))
        b0 = (v0 * 4) + toint(v1 / 16)
        result = result + _b64_to_char(b0)
        v2 = 0
        v3 = 0
        if i + 2 < n:
            v2 = _b64_val(clean.sub(i+2, i+3))
            b1 = ((v1 % 16) * 16) + toint(v2 / 4)
            result = result + _b64_to_char(b1)
        if i + 3 < n:
            v3 = _b64_val(clean.sub(i+3, i+4))
            b2 = ((v2 % 4) * 64) + v3
            result = result + _b64_to_char(b2)
        i = i + 4
    return result

func _b64_to_char(code):
    _PRINTABLE = " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~"
    if code == 10:
        return "\n"
    if code == 13:
        return "\r"
    if code == 9:
        return "\t"
    if code >= 32 and code <= 126:
        return _PRINTABLE.sub(code - 32, code - 31)
    return ""

func encode_url(data):
    s = encode(data)
    s = s.replace("+", "-")
    s = s.replace("/", "_")
    s = s.replace("=", "")
    return s
