# stdlib/stats.sp -- Statistics for SPECTRA
import math

func mean(lst):
    if len(lst) == 0:
        return 0.0
    return sum(lst) * 1.0 / (len(lst) * 1.0)

func _sorted_copy(lst):
    copy = []
    for item in lst:
        copy.append(item)
    copy.sort()
    return copy

func median(lst):
    if len(lst) == 0:
        return 0.0
    s = _sorted_copy(lst)
    n = len(s)
    mid = toint(n / 2)
    if n % 2 == 0:
        return (s[mid-1] + s[mid]) * 1.0 / 2.0
    return s[mid] * 1.0

func mode(lst):
    if len(lst) == 0:
        return null
    counts = {}
    keys = []
    for item in lst:
        k = tostr(item)
        if counts.has(k):
            counts[k] = counts[k] + 1
        else:
            counts.set(k, 1)
            keys.append(item)
    best = null
    best_count = 0
    for key in keys:
        c = counts[tostr(key)]
        if c > best_count:
            best_count = c
            best = key
    return best

func variance(lst):
    n = len(lst)
    if n < 2:
        return 0.0
    m = mean(lst)
    sum_sq = 0.0
    for item in lst:
        diff = item * 1.0 - m
        sum_sq = sum_sq + diff * diff
    return sum_sq / (n * 1.0 - 1.0)

func population_variance(lst):
    n = len(lst)
    if n == 0:
        return 0.0
    m = mean(lst)
    sum_sq = 0.0
    for item in lst:
        diff = item * 1.0 - m
        sum_sq = sum_sq + diff * diff
    return sum_sq / (n * 1.0)

func stdev(lst):
    return math.sqrt(variance(lst))

func population_stdev(lst):
    return math.sqrt(population_variance(lst))

func percentile(lst, p):
    if len(lst) == 0:
        return 0.0
    s = _sorted_copy(lst)
    n = len(s)
    idx = tofloat(p) / 100.0 * (n - 1)
    lo = toint(idx)
    hi = lo + 1
    if hi >= n:
        return s[n-1] * 1.0
    frac = idx - lo * 1.0
    return s[lo] * 1.0 + frac * (s[hi] * 1.0 - s[lo] * 1.0)

func quantiles(lst):
    result = {}
    result.set("q1", percentile(lst, 25))
    result.set("q2", percentile(lst, 50))
    result.set("q3", percentile(lst, 75))
    result.set("iqr", percentile(lst, 75) - percentile(lst, 25))
    return result

func describe(lst):
    if len(lst) == 0:
        return {}
    s = _sorted_copy(lst)
    result = {}
    result.set("count",  len(lst))
    result.set("min",    s[0] * 1.0)
    result.set("max",    s[len(s)-1] * 1.0)
    result.set("mean",   mean(lst))
    result.set("median", median(lst))
    result.set("stdev",  stdev(lst))
    result.set("p25",    percentile(lst, 25))
    result.set("p75",    percentile(lst, 75))
    return result

func normalize_list(lst):
    if len(lst) == 0:
        return []
    s = _sorted_copy(lst)
    mn = s[0] * 1.0
    mx = s[len(s)-1] * 1.0
    rng = (mx - mn) * 1.0
    if rng == 0.0:
        result = []
        for item in lst:
            result.append(0.0)
        return result
    result = []
    for item in lst:
        result.append((item * 1.0 - mn) / rng)
    return result

func z_scores(lst):
    if len(lst) < 2:
        return lst
    m = mean(lst)
    s = stdev(lst)
    if s == 0.0:
        result = []
        for item in lst:
            result.append(0.0)
        return result
    result = []
    for item in lst:
        result.append((item * 1.0 - m) / s)
    return result

func correlation(xs, ys):
    n = len(xs)
    if n != len(ys) or n < 2:
        return null
    mx = mean(xs)
    my = mean(ys)
    num = 0.0
    dx2 = 0.0
    dy2 = 0.0
    i = 0
    while i < n:
        dx = xs[i] * 1.0 - mx
        dy = ys[i] * 1.0 - my
        num = num + dx * dy
        dx2 = dx2 + dx * dx
        dy2 = dy2 + dy * dy
        i = i + 1
    denom = math.sqrt(dx2 * dy2)
    if denom == 0.0:
        return 0.0
    return num / denom
