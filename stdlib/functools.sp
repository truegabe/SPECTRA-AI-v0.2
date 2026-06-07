# stdlib/functools.sp -- Higher-order functions for SPECTRA
#
# reduce(fn, list)          -- fold left: fn(fn(fn(a,b),c),d)
# reduce_r(fn, list)        -- fold right
# compose(f, g)             -- returns fn(x) = f(g(x))  [not directly possible]
# pipe(val, fns)            -- apply list of functions in sequence
# apply_n(fn, x, n)         -- apply fn to x, n times
# memoize_key(fn, cache, k) -- manual memoize: call fn(k) only if not in cache
# flip(fn)                  -- flip two-arg function: fn(b, a) instead of fn(a, b)
# identity(x)               -- returns x unchanged
# constant(v)               -- returns a function that always returns v
# negate(pred)              -- returns fn(x) = not pred(x)
# juxt(fns, x)              -- apply list of functions to same x, return results

func reduce(fn, lst):
    n = len(lst)
    if n == 0:
        return null
    acc = lst[0]
    i = 1
    while i < n:
        acc = fn(acc, lst[i])
        i = i + 1
    return acc

func reduce_r(fn, lst):
    n = len(lst)
    if n == 0:
        return null
    acc = lst[n - 1]
    i = n - 2
    while i >= 0:
        acc = fn(lst[i], acc)
        i = i - 1
    return acc

func reduce_init(fn, lst, init):
    acc = init
    for item in lst:
        acc = fn(acc, item)
    return acc

func pipe(val, fns):
    result = val
    for fn in fns:
        result = fn(result)
    return result

func apply_n(fn, x, n):
    result = x
    i = 0
    while i < n:
        result = fn(result)
        i = i + 1
    return result

func memoize_key(fn, cache, k):
    key = tostr(k)
    if cache.has(key):
        return cache[key]
    val = fn(k)
    cache.set(key, val)
    return val

func identity(x):
    return x

func negate(pred, x):
    return not pred(x)

func juxt(fns, x):
    results = []
    for fn in fns:
        results.append(fn(x))
    return results

func do_n_times(fn, n):
    i = 0
    while i < n:
        fn(i)
        i = i + 1

func partial1(fn, arg1):
    # Returns a "bound" version — call as partial_call(fn, arg1, x)
    # SPECTRA can't return closures, so use partial_call instead
    result = {}
    result.set("fn", fn)
    result.set("arg1", arg1)
    return result

func partial_call(p, x):
    return p["fn"](p["arg1"], x)

func flip_call(fn, a, b):
    return fn(b, a)
