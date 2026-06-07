# stdlib/string_utils.sp -- Extended string operations for SPECTRA
#
# Usage:  import stdlib/string_utils as su
#
# Functions:
#   join(list, sep)          -- join list of strings with separator
#   starts_with(s, prefix)   -- true if s begins with prefix
#   ends_with(s, suffix)     -- true if s ends with suffix
#   pad_left(s, n, ch)       -- pad s to width n on the left
#   pad_right(s, n, ch)      -- pad s to width n on the right
#   repeat(s, n)             -- repeat string n times
#   count(s, sub)            -- count non-overlapping occurrences of sub in s
#   trim_left(s)             -- strip leading whitespace
#   trim_right(s)            -- strip trailing whitespace
#   char_at(s, i)            -- single character at index i
#   format(template, args)   -- replace {0} {1} ... with args list values
#   is_digit(s)              -- true if all chars are 0-9
#   is_alpha(s)              -- true if all chars are a-z or A-Z
#   is_alnum(s)              -- true if all chars are alphanumeric
#   title_case(s)            -- capitalize first letter of each word
#   reverse(s)               -- reverse a string
#   index_of_nth(s,sub,n)    -- index of nth occurrence of sub in s


func join(lst, sep):
    if len(lst) == 0:
        return ""
    result = lst[0]
    i = 1
    while i < len(lst):
        result = result + sep + lst[i]
        i = i + 1
    return result


func starts_with(s, prefix):
    if len(prefix) > len(s):
        return false
    return s.sub(0, len(prefix)) == prefix


func ends_with(s, suffix):
    if len(suffix) > len(s):
        return false
    return s.sub(len(s) - len(suffix)) == suffix


func pad_left(s, n, ch):
    result = s
    while len(result) < n:
        result = ch + result
    return result


func pad_right(s, n, ch):
    result = s
    while len(result) < n:
        result = result + ch
    return result


func str_repeat(s, n):
    result = ""
    i = 0
    while i < n:
        result = result + s
        i = i + 1
    return result


func str_count(s, sub):
    if len(sub) == 0:
        return 0
    n = 0
    pos = s.find(sub)
    while pos >= 0:
        n = n + 1
        rest = s.sub(pos + len(sub))
        next_pos = rest.find(sub)
        if next_pos < 0:
            pos = -1
        else:
            pos = next_pos + 0
            s = rest
    return n


func trim_left(s):
    i = 0
    while i < len(s):
        c = s.sub(i, i+1)
        if c == " " or c == "\t" or c == "\n" or c == "\r":
            i = i + 1
        else:
            break
    return s.sub(i)


func trim_right(s):
    i = len(s)
    while i > 0:
        c = s.sub(i-1, i)
        if c == " " or c == "\t" or c == "\n" or c == "\r":
            i = i - 1
        else:
            break
    return s.sub(0, i)


func char_at(s, i):
    if i < 0 or i >= len(s):
        return ""
    return s.sub(i, i+1)


func format(template, args):
    result = template
    i = 0
    while i < len(args):
        placeholder = "{" + tostr(i) + "}"
        result = result.replace(placeholder, tostr(args[i]))
        i = i + 1
    return result


func is_digit(s):
    if len(s) == 0:
        return false
    i = 0
    while i < len(s):
        c = s.sub(i, i+1)
        if not (c >= "0" and c <= "9"):
            return false
        i = i + 1
    return true


func is_alpha(s):
    if len(s) == 0:
        return false
    i = 0
    while i < len(s):
        c = s.sub(i, i+1)
        if not ((c >= "a" and c <= "z") or (c >= "A" and c <= "Z")):
            return false
        i = i + 1
    return true


func is_alnum(s):
    if len(s) == 0:
        return false
    i = 0
    while i < len(s):
        c = s.sub(i, i+1)
        ok = (c >= "a" and c <= "z") or (c >= "A" and c <= "Z") or (c >= "0" and c <= "9")
        if not ok:
            return false
        i = i + 1
    return true


func title_case(s):
    words = s.split(" ")
    result = []
    for w in words:
        if len(w) == 0:
            result.append(w)
        else:
            cap = w.sub(0, 1).upper() + w.sub(1).lower()
            result.append(cap)
    return join(result, " ")


func reverse(s):
    result = ""
    i = len(s) - 1
    while i >= 0:
        result = result + s.sub(i, i+1)
        i = i - 1
    return result


func index_of_nth(s, sub, n):
    count2 = 0
    pos = 0
    while pos <= len(s) - len(sub):
        found = s.sub(pos).find(sub)
        if found < 0:
            return -1
        real_pos = pos + found
        count2 = count2 + 1
        if count2 == n:
            return real_pos
        pos = real_pos + len(sub)
    return -1
