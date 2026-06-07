# stdlib/colllib.sp -- Data structures for SPECTRA
# Queue, Stack, Set, Counter, DefaultDict

# ── Queue (FIFO) ──────────────────────────────────────────────────────────────
func queue_new():
    q = {}
    q.set("items", [])
    q.set("head", 0)
    return q

func queue_push(q, item):
    q["items"].append(item)

func queue_pop(q):
    items = q["items"]
    h = q["head"]
    if h >= len(items):
        return null
    val = items[h]
    q["head"] = h + 1
    return val

func queue_peek(q):
    items = q["items"]
    h = q["head"]
    if h >= len(items):
        return null
    return items[h]

func queue_size(q):
    return len(q["items"]) - q["head"]

func queue_empty(q):
    return queue_size(q) == 0

# ── Stack (LIFO) ──────────────────────────────────────────────────────────────
func stack_new():
    s = {}
    s.set("items", [])
    return s

func stack_push(s, item):
    s["items"].append(item)

func stack_pop(s):
    items = s["items"]
    n = len(items)
    if n == 0:
        return null
    val = items[n - 1]
    new_items = []
    i = 0
    while i < n - 1:
        new_items.append(items[i])
        i = i + 1
    s["items"] = new_items
    return val

func stack_peek(s):
    items = s["items"]
    n = len(items)
    if n == 0:
        return null
    return items[n - 1]

func stack_size(s):
    return len(s["items"])

func stack_empty(s):
    return len(s["items"]) == 0

# ── Set (fast membership, maintains insertion-order key list) ─────────────────
# Internal: {"_d": {key:1, ...}, "_keys": [key, ...]}
func set_new():
    s = {}
    s.set("_d", {})
    s.set("_keys", [])
    return s

func set_add(s, item):
    k = tostr(item)
    if not s["_d"].has(k):
        s["_d"].set(k, 1)
        s["_keys"].append(item)

func set_has(s, item):
    return s["_d"].has(tostr(item))

func set_remove(s, item):
    k = tostr(item)
    if s["_d"].has(k):
        new_d = {}
        new_keys = []
        i = 0
        keys = s["_keys"]
        while i < len(keys):
            if tostr(keys[i]) != k:
                new_d.set(tostr(keys[i]), 1)
                new_keys.append(keys[i])
            i = i + 1
        s["_d"] = new_d
        s["_keys"] = new_keys

func set_size(s):
    return len(s["_keys"])

func set_values(s):
    result = []
    i = 0
    keys = s["_keys"]
    while i < len(keys):
        result.append(keys[i])
        i = i + 1
    return result

func set_empty(s):
    return len(s["_keys"]) == 0

# ── Counter (dict with integer counts, maintains key list) ────────────────────
# Internal: {"_d": {key:count, ...}, "_keys": [key, ...]}
func counter_new():
    c = {}
    c.set("_d", {})
    c.set("_keys", [])
    return c

func counter_add(c, key):
    k = tostr(key)
    d = c["_d"]
    if d.has(k):
        d[k] = d[k] + 1
    else:
        d.set(k, 1)
        c["_keys"].append(key)

func counter_add_n(c, key, n):
    k = tostr(key)
    d = c["_d"]
    if d.has(k):
        d[k] = d[k] + n
    else:
        d.set(k, n)
        c["_keys"].append(key)

func counter_get(c, key):
    k = tostr(key)
    d = c["_d"]
    if d.has(k):
        return d[k]
    return 0

func counter_items(c):
    result = []
    keys = c["_keys"]
    i = 0
    while i < len(keys):
        key = keys[i]
        result.append([key, c["_d"][tostr(key)]])
        i = i + 1
    return result

func counter_most_common(c, n):
    items = counter_items(c)
    # Sort descending by count (selection sort)
    i = 0
    while i < len(items):
        j = i + 1
        while j < len(items):
            if items[j][1] > items[i][1]:
                tmp = items[i]
                items[i] = items[j]
                items[j] = tmp
            j = j + 1
        i = i + 1
    result = []
    k = 0
    while k < n and k < len(items):
        result.append(items[k])
        k = k + 1
    return result

# ── DefaultDict (dict with default value) ─────────────────────────────────────
func defdict_new(default_val):
    d = {}
    d.set("_data", {})
    d.set("_default", default_val)
    d.set("_keys", [])
    return d

func defdict_get(d, key):
    k = tostr(key)
    data = d["_data"]
    if data.has(k):
        return data[k]
    return d["_default"]

func defdict_set(d, key, val):
    k = tostr(key)
    data = d["_data"]
    if not data.has(k):
        d["_keys"].append(key)
    data.set(k, val)

func defdict_has(d, key):
    return d["_data"].has(tostr(key))

func defdict_keys(d):
    return d["_keys"]
