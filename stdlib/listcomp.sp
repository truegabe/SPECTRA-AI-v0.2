# stdlib/listcomp.sp -- List/dict comprehension replacements
# SPECTRA's [x for x in ...] syntax is broken (returns empty).
# These functions replicate the pattern properly.
#
# lc(fn, iterable)              -- [fn(x) for x in iterable]
# lc_if(fn, pred, iterable)     -- [fn(x) for x in iterable if pred(x)]
# dc(key_fn, val_fn, iterable)  -- {key_fn(x): val_fn(x) for x in iterable}
# dc_if(kf,vf,pred,iterable)    -- dict comp with filter
# lc_flat(fn, iterable)         -- flatten one level: [y for x in it for y in fn(x)]
# lc_range(fn, n)               -- [fn(i) for i in range(n)]
# lc_range_if(fn, pred, n)      -- [fn(i) for i in range(n) if pred(i)]
# group_by(key_fn, iterable)    -- {key: [items]} grouping

func lc(fn, iterable):
    result = []
    for item in iterable:
        result.append(fn(item))
    return result

func lc_if(fn, pred, iterable):
    result = []
    for item in iterable:
        if pred(item):
            result.append(fn(item))
    return result

func dc(key_fn, val_fn, iterable):
    result = {}
    for item in iterable:
        result.set(tostr(key_fn(item)), val_fn(item))
    return result

func dc_if(key_fn, val_fn, pred, iterable):
    result = {}
    for item in iterable:
        if pred(item):
            result.set(tostr(key_fn(item)), val_fn(item))
    return result

func lc_flat(fn, iterable):
    result = []
    for item in iterable:
        sub = fn(item)
        for s in sub:
            result.append(s)
    return result

func lc_range(fn, n):
    result = []
    i = 0
    while i < n:
        result.append(fn(i))
        i = i + 1
    return result

func lc_range_if(fn, pred, n):
    result = []
    i = 0
    while i < n:
        if pred(i):
            result.append(fn(i))
        i = i + 1
    return result

func group_by(key_fn, iterable):
    result = {}
    keys = []
    for item in iterable:
        k = tostr(key_fn(item))
        if result.has(k):
            result[k].append(item)
        else:
            result.set(k, [item])
            keys.append(k)
    out = {}
    out.set("_data", result)
    out.set("_keys", keys)
    return out

func group_keys(g):
    return g["_keys"]

func group_items(g, key):
    d = g["_data"]
    k = tostr(key)
    if d.has(k):
        return d[k]
    return []
