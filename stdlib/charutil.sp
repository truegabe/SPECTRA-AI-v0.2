# stdlib/charutil.sp -- chr/ord equivalents for SPECTRA
# SPECTRA has no chr() or ord() built-ins.
# char_code(c) -> integer code point (0-127 for ASCII)
# code_char(n) -> single character string
# is_upper(c), is_lower(c), is_digit_c(c), is_alpha_c(c), is_alnum_c(c)
# to_upper(c), to_lower(c) -- single char case conversion
# str_to_upper(s), str_to_lower(s) -- whole string (strings already have .upper()/.lower())

# ASCII lookup tables (only need upper half since lower is predictable)
_DIGITS = "0123456789"
_UPPERS = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
_LOWERS = "abcdefghijklmnopqrstuvwxyz"
_PRINTABLE = " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~"

func char_code(c):
    if c == null or len(c) == 0:
        return -1
    # ASCII space = 32, printable range 32-126
    ch = c.sub(0, 1)
    pos = _PRINTABLE.find(ch)
    if pos >= 0:
        return pos + 32
    # Control chars and extended — approximate
    if ch == "\n":
        return 10
    if ch == "\r":
        return 13
    if ch == "\t":
        return 9
    return -1

func code_char(n):
    if n == 9:
        return "\t"
    if n == 10:
        return "\n"
    if n == 13:
        return "\r"
    if n >= 32 and n <= 126:
        return _PRINTABLE.sub(n - 32, n - 31)
    return ""

func is_upper(c):
    return _UPPERS.find(c) >= 0

func is_lower(c):
    return _LOWERS.find(c) >= 0

func is_digit_c(c):
    return _DIGITS.find(c) >= 0

func is_alpha_c(c):
    return is_upper(c) or is_lower(c)

func is_alnum_c(c):
    return is_alpha_c(c) or is_digit_c(c)

func to_upper(c):
    pos = _LOWERS.find(c)
    if pos >= 0:
        return _UPPERS.sub(pos, pos+1)
    return c

func to_lower(c):
    pos = _UPPERS.find(c)
    if pos >= 0:
        return _LOWERS.sub(pos, pos+1)
    return c

func str_to_codes(s):
    result = []
    i = 0
    while i < len(s):
        result.append(char_code(s.sub(i, i+1)))
        i = i + 1
    return result

func codes_to_str(codes):
    result = ""
    for code in codes:
        result = result + code_char(code)
    return result

func str_is_digit(s):
    if len(s) == 0:
        return false
    i = 0
    while i < len(s):
        if not is_digit_c(s.sub(i, i+1)):
            return false
        i = i + 1
    return true

func str_is_alpha(s):
    if len(s) == 0:
        return false
    i = 0
    while i < len(s):
        if not is_alpha_c(s.sub(i, i+1)):
            return false
        i = i + 1
    return true

func str_is_alnum(s):
    if len(s) == 0:
        return false
    i = 0
    while i < len(s):
        if not is_alnum_c(s.sub(i, i+1)):
            return false
        i = i + 1
    return true
