# stdlib/sortlib.sp -- Sorting with key function for SPECTRA
# sorted(list, key_fn) is broken in SPECTRA — use sort_by() instead.
#
# sort_by(list, key_fn)     -- stable merge sort with key function
# sort_asc(list)            -- sort numbers/strings ascending (uses built-in sort())
# sort_desc(list)           -- sort descending
# sort_by_desc(list, key_fn)-- sort descending by key
# argsort(list)             -- return sorted indices
# top_n(list, n, key_fn)    -- top n items by key (partial sort)
# bottom_n(list, n, key_fn) -- bottom n items by key

func _merge(left, right, key_fn):
    result = []
    li = 0
    ri = 0
    while li < len(left) and ri < len(right):
        lk = key_fn(left[li])
        rk = key_fn(right[ri])
        if lk <= rk:
            result.append(left[li])
            li = li + 1
        else:
            result.append(right[ri])
            ri = ri + 1
    while li < len(left):
        result.append(left[li])
        li = li + 1
    while ri < len(right):
        result.append(right[ri])
        ri = ri + 1
    return result

func sort_by(lst, key_fn):
    n = len(lst)
    if n <= 1:
        return lst
    mid = toint(n / 2)
    left = []
    right = []
    i = 0
    while i < mid:
        left.append(lst[i])
        i = i + 1
    while i < n:
        right.append(lst[i])
        i = i + 1
    left = sort_by(left, key_fn)
    right = sort_by(right, key_fn)
    return _merge(left, right, key_fn)

func _identity_key(x):
    return x

func sort_asc(lst):
    copy = []
    for item in lst:
        copy.append(item)
    copy.sort()
    return copy

func sort_desc(lst):
    asc = sort_asc(lst)
    result = []
    i = len(asc) - 1
    while i >= 0:
        result.append(asc[i])
        i = i - 1
    return result

func _neg_key(key_fn, x):
    v = key_fn(x)
    if type(v) == "int" or type(v) == "float":
        return v * -1
    return v

func sort_by_desc(lst, key_fn):
    asc = sort_by(lst, key_fn)
    result = []
    i = len(asc) - 1
    while i >= 0:
        result.append(asc[i])
        i = i - 1
    return result

func argsort(lst):
    indexed = []
    i = 0
    while i < len(lst):
        indexed.append([i, lst[i]])
        i = i + 1
    func get_val(pair): return pair[1]
    sorted_idx = sort_by(indexed, get_val)
    result = []
    for pair in sorted_idx:
        result.append(pair[0])
    return result

func top_n(lst, n, key_fn):
    sorted_lst = sort_by_desc(lst, key_fn)
    result = []
    i = 0
    while i < n and i < len(sorted_lst):
        result.append(sorted_lst[i])
        i = i + 1
    return result

func bottom_n(lst, n, key_fn):
    sorted_lst = sort_by(lst, key_fn)
    result = []
    i = 0
    while i < n and i < len(sorted_lst):
        result.append(sorted_lst[i])
        i = i + 1
    return result
