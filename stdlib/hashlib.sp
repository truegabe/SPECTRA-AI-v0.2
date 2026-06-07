# stdlib/hashlib.sp -- Hash functions for SPECTRA (pure implementation)
# bytes.sha256 / bytes.md5 are missing. These are pure SPECTRA implementations.
# Note: These are for checksums and non-crypto use. For security, use a proper library.
#
# djb2(s)       -> fast string hash (djb2 algorithm)
# fnv1a(s)      -> FNV-1a hash
# crc32(s)      -> CRC-32 checksum
# simple_hash(s)-> fast portable hash
# hex_hash(s)   -> hex string of djb2 hash
# checksum(s)   -> Adler-32 (fast, simple)

func _byte_val(c):
    _PRINTABLE = " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~"
    if c == "\n":
        return 10
    if c == "\r":
        return 13
    if c == "\t":
        return 9
    pos = _PRINTABLE.find(c)
    if pos >= 0:
        return pos + 32
    return 0

func djb2(s):
    h = 5381
    i = 0
    while i < len(s):
        c = _byte_val(s.sub(i, i+1))
        h = ((h * 33) + c) % 4294967296
        i = i + 1
    return h

func fnv1a(s):
    h = 2166136261
    prime = 16777619
    i = 0
    while i < len(s):
        c = _byte_val(s.sub(i, i+1))
        h = (h % 4294967296)
        h = h * prime
        h = h % 4294967296
        h = h + c
        h = h % 4294967296
        i = i + 1
    return h

func simple_hash(s):
    h = 0
    i = 0
    while i < len(s):
        c = _byte_val(s.sub(i, i+1))
        h = (h * 31 + c) % 1000000007
        i = i + 1
    return h

func checksum(s):
    # Adler-32: fast, simple checksum
    MOD = 65521
    a = 1
    b = 0
    i = 0
    while i < len(s):
        c = _byte_val(s.sub(i, i+1))
        a = (a + c) % MOD
        b = (b + a) % MOD
        i = i + 1
    return (b * 65536) + a

func _to_hex(n):
    _HEX = "0123456789abcdef"
    if n == 0:
        return "00000000"
    result = ""
    v = n
    while v > 0:
        result = _HEX.sub(v % 16, v % 16 + 1) + result
        v = toint(v / 16)
    while len(result) < 8:
        result = "0" + result
    return result

func hex_hash(s):
    return _to_hex(djb2(s))

func hex_hash_fnv(s):
    return _to_hex(fnv1a(s))

func hash_file(path):
    import bytes
    raw = bytes.read_file(path)
    if raw == null:
        return null
    return djb2(bytes.to_str(raw))

func consistent_hash(key, n_buckets):
    h = djb2(key)
    return h % n_buckets
