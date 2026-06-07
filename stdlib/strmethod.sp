# stdlib/strmethod.sp -- Missing string methods for SPECTRA
# str.isdigit(), str.isalpha(), str.center(), str.zfill() etc don't exist.

func is_digit(s):
    if len(s) == 0:
        return false
    i = 0
    while i < len(s):
        c = s.sub(i, i+1)
        if c < "0" or c > "9":
            return false
        i = i + 1
    return true

func is_alpha(s):
    if len(s) == 0:
        return false
    i = 0
    while i < len(s):
        c = s.sub(i, i+1)
        lower = c.lower()
        ok = lower >= "a" and lower <= "z"
        if not ok:
            return false
        i = i + 1
    return true

func is_alnum(s):
    if len(s) == 0:
        return false
    i = 0
    while i < len(s):
        c = s.sub(i, i+1)
        lower = c.lower()
        digit = c >= "0" and c <= "9"
        alpha = lower >= "a" and lower <= "z"
        if not digit and not alpha:
            return false
        i = i + 1
    return true

func is_space(s):
    if len(s) == 0:
        return true
    i = 0
    while i < len(s):
        c = s.sub(i, i+1)
        ok = c == " " or c == "\t" or c == "\n" or c == "\r"
        if not ok:
            return false
        i = i + 1
    return true

func is_upper(s):
    if len(s) == 0:
        return false
    i = 0
    while i < len(s):
        c = s.sub(i, i+1)
        if c >= "a" and c <= "z":
            return false
        i = i + 1
    return true

func is_lower(s):
    if len(s) == 0:
        return false
    i = 0
    while i < len(s):
        c = s.sub(i, i+1)
        if c >= "A" and c <= "Z":
            return false
        i = i + 1
    return true

func center(s, width, fillch):
    n = len(s)
    if n >= width:
        return s
    total_pad = width - n
    left_pad = toint(total_pad / 2)
    right_pad = total_pad - left_pad
    result = ""
    i = 0
    while i < left_pad:
        result = result + fillch
        i = i + 1
    result = result + s
    i = 0
    while i < right_pad:
        result = result + fillch
        i = i + 1
    return result

func ljust(s, width, fillch):
    result = s
    while len(result) < width:
        result = result + fillch
    return result

func rjust(s, width, fillch):
    result = s
    while len(result) < width:
        result = fillch + result
    return result

func zfill(s, width):
    return rjust(s, width, "0")

func count_sub(s, sub):
    if len(sub) == 0:
        return 0
    n = 0
    pos = 0
    while pos <= len(s) - len(sub):
        found = s.sub(pos).find(sub)
        if found < 0:
            return n
        n = n + 1
        pos = pos + found + len(sub)
    return n

func lstrip(s):
    i = 0
    while i < len(s):
        c = s.sub(i, i+1)
        ok = c == " " or c == "\t" or c == "\n" or c == "\r"
        if not ok:
            break
        i = i + 1
    return s.sub(i)

func rstrip(s):
    i = len(s)
    while i > 0:
        c = s.sub(i-1, i)
        ok = c == " " or c == "\t" or c == "\n" or c == "\r"
        if not ok:
            break
        i = i - 1
    return s.sub(0, i)

func removeprefix(s, prefix):
    if len(prefix) <= len(s) and s.sub(0, len(prefix)) == prefix:
        return s.sub(len(prefix))
    return s

func removesuffix(s, suffix):
    if len(suffix) <= len(s) and s.sub(len(s)-len(suffix)) == suffix:
        return s.sub(0, len(s)-len(suffix))
    return s

func capitalize(s):
    if len(s) == 0:
        return s
    return s.sub(0,1).upper() + s.sub(1).lower()

func title(s):
    words = s.split(" ")
    result = []
    for w in words:
        result.append(capitalize(w))
    r = result[0]
    i = 1
    while i < len(result):
        r = r + " " + result[i]
        i = i + 1
    return r

func split_lines(s):
    lines = []
    cur = ""
    i = 0
    while i < len(s):
        c = s.sub(i, i+1)
        if c == "\n":
            lines.append(cur)
            cur = ""
        else:
            if c == "\r":
                lines.append(cur)
                cur = ""
                if i + 1 < len(s) and s.sub(i+1, i+2) == "\n":
                    i = i + 1
            else:
                cur = cur + c
        i = i + 1
    if len(cur) > 0:
        lines.append(cur)
    return lines

func str_mul(s, n):
    result = ""
    i = 0
    while i < n:
        result = result + s
        i = i + 1
    return result
