# stdlib/numbase.sp -- Number base conversion for SPECTRA
# SPECTRA has no hex(), bin(), oct() built-ins.
_HEX_CHARS = "0123456789abcdef"
_HEX_UPPER = "0123456789ABCDEF"

func to_base(n, base):
    if n == 0:
        return "0"
    neg = n < 0
    if neg:
        n = -n
    digits = ""
    while n > 0:
        digits = _HEX_CHARS.sub(n % base, (n % base) + 1) + digits
        n = toint(n / base)
    if neg:
        digits = "-" + digits
    return digits

func to_hex(n):
    if n == 0:
        return "0x0"
    neg = n < 0
    if neg:
        n = -n
    digits = ""
    while n > 0:
        digits = _HEX_CHARS.sub(n % 16, (n % 16) + 1) + digits
        n = toint(n / 16)
    if neg:
        return "-0x" + digits
    return "0x" + digits

func to_hex_upper(n):
    h = to_hex(n)
    return h.upper()

func to_bin(n):
    if n == 0:
        return "0b0"
    neg = n < 0
    if neg:
        n = -n
    digits = ""
    while n > 0:
        digits = tostr(n % 2) + digits
        n = toint(n / 2)
    if neg:
        return "-0b" + digits
    return "0b" + digits

func to_oct(n):
    if n == 0:
        return "0o0"
    neg = n < 0
    if neg:
        n = -n
    digits = ""
    while n > 0:
        digits = tostr(n % 8) + digits
        n = toint(n / 8)
    if neg:
        return "-0o" + digits
    return "0o" + digits

func from_hex(s):
    clean = s.lower()
    if clean.find("0x") == 0:
        clean = clean.sub(2)
    neg = false
    if clean.find("-") == 0:
        neg = true
        clean = clean.sub(1)
    result = 0
    i = 0
    while i < len(clean):
        c = clean.sub(i, i+1)
        pos = _HEX_CHARS.find(c)
        if pos < 0:
            return null
        result = result * 16 + pos
        i = i + 1
    if neg:
        result = -result
    return result

func from_bin(s):
    clean = s
    if clean.find("0b") == 0:
        clean = clean.sub(2)
    neg = false
    if clean.find("-") == 0:
        neg = true
        clean = clean.sub(1)
    result = 0
    i = 0
    while i < len(clean):
        c = clean.sub(i, i+1)
        if c == "1":
            result = result * 2 + 1
        else:
            result = result * 2
        i = i + 1
    if neg:
        result = -result
    return result

func from_oct(s):
    clean = s
    if clean.find("0o") == 0:
        clean = clean.sub(2)
    result = 0
    i = 0
    while i < len(clean):
        c = clean.sub(i, i+1)
        d = toint(c)
        result = result * 8 + d
        i = i + 1
    return result

func to_base_str(n, base, prefix):
    s = to_base(n, base)
    return prefix + s
