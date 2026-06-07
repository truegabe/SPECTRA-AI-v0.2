# stdlib/itertools.sp -- Iterator utilities for SPECTRA
#
# chain(lists)         -- concatenate lists: [[1,2],[3,4]] -> [1,2,3,4]
# flatten(nested)      -- flatten arbitrarily deep (one level safe)
# take(n, lst)         -- first n elements
# drop(n, lst)         -- skip first n elements
# take_while(pred,lst) -- take while predicate true
# drop_while(pred,lst) -- drop while predicate true
# sliding(lst, n)      -- sliding window of size n
# chunks(lst, n)       -- split into chunks of size n
# interleave(a, b)     -- [a0,b0,a1,b1,...]
# uniq(lst)            -- deduplicate preserving order
# uniq_by(lst, key_fn) -- deduplicate by key
# partition(pred, lst) -- split into [truthy, falsy]
# pairwise(lst)        -- [(lst[0],lst[1]), (lst[1],lst[2]), ...]
# cycle(lst, n)        -- repeat list n times
# count_items(lst)     -- {item: count} frequency map

func chain(lists):
    result = []
    for lst in lists:
        for item in lst:
            result.append(item)
    return result

func flatten(nested):
    result = []
    for item in nested:
        if type(item) == "list":
            for sub in item:
                result.append(sub)
        else:
            result.append(item)
    return result

func take(n, lst):
    result = []
    i = 0
    while i < n and i < len(lst):
        result.append(lst[i])
        i = i + 1
    return result

func drop(n, lst):
    result = []
    i = n
    while i < len(lst):
        result.append(lst[i])
        i = i + 1
    return result

func take_while(pred, lst):
    result = []
    done = false
    for item in lst:
        if not done and pred(item):
            result.append(item)
        else:
            done = true
    return result

func drop_while(pred, lst):
    result = []
    dropping = true
    for item in lst:
        if dropping and pred(item):
            dropping = true
        else:
            dropping = false
            result.append(item)
    return result

func sliding(lst, n):
    result = []
    i = 0
    while i + n <= len(lst):
        window = []
        j = 0
        while j < n:
            window.append(lst[i + j])
            j = j + 1
        result.append(window)
        i = i + 1
    return result

func chunks(lst, n):
    result = []
    i = 0
    while i < len(lst):
        chunk = []
        j = 0
        while j < n and i + j < len(lst):
            chunk.append(lst[i + j])
            j = j + 1
        result.append(chunk)
        i = i + n
    return result

func interleave(a, b):
    result = []
    n = len(a)
    if len(b) < n:
        n = len(b)
    i = 0
    while i < n:
        result.append(a[i])
        result.append(b[i])
        i = i + 1
    while i < len(a):
        result.append(a[i])
        i = i + 1
    while i < len(b):
        result.append(b[i])
        i = i + 1
    return result

func uniq(lst):
    seen = {}
    result = []
    for item in lst:
        k = tostr(item)
        if not seen.has(k):
            seen.set(k, 1)
            result.append(item)
    return result

func uniq_by(lst, key_fn):
    seen = {}
    result = []
    for item in lst:
        k = tostr(key_fn(item))
        if not seen.has(k):
            seen.set(k, 1)
            result.append(item)
    return result

func partition(pred, lst):
    yes = []
    no = []
    for item in lst:
        if pred(item):
            yes.append(item)
        else:
            no.append(item)
    return [yes, no]

func pairwise(lst):
    result = []
    i = 0
    while i + 1 < len(lst):
        result.append([lst[i], lst[i+1]])
        i = i + 1
    return result

func cycle(lst, n):
    result = []
    i = 0
    while i < n:
        for item in lst:
            result.append(item)
        i = i + 1
    return result

func count_items(lst):
    data = {}
    keys = []
    for item in lst:
        k = tostr(item)
        if data.has(k):
            data[k] = data[k] + 1
        else:
            data.set(k, 1)
            keys.append(item)
    out = {}
    out.set("_data", data)
    out.set("_keys", keys)
    return out

func count_get(c, item):
    k = tostr(item)
    d = c["_data"]
    if d.has(k):
        return d[k]
    return 0
