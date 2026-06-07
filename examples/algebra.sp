# Algebra Gate -- core types
#
# Concept / Gate / Algebra structs + constructors and accessors.
# Field types are SPECTRA-informational (not enforced at runtime);
# in particular `vector: bytes` holds a bytes.f32arr handle.
#
# IDs are dense u32 starting at 0.  The algebra's name->id index
# lives in the top-level Algebra dict, not on the Concept itself.

import bytes


# ---------------------------------------------------------------------
# Constants -- defaults for the MVP brain
# ---------------------------------------------------------------------

func default_embedding_dim():
    return 128

func algebra_magic():
    # Four-byte file magic: bytes for 'A','L','G','B'
    return [65, 76, 71, 66]

func algebra_version():
    return 1


# ---------------------------------------------------------------------
# Concept -- a node in the algebra.  One concept = one named entity
# (subject in KG terms).  Multiple meaning-branches lift polysemy
# to the type level.
# ---------------------------------------------------------------------

struct Concept:
    id:           int          # u32 dense id
    name:         str
    vector:       bytes        # f32arr of length D (semantic embedding)
    branches:     list         # list of Branch (1 by default)


struct Branch:
    context_vec:  bytes        # f32arr of length D (this branch's neighborhood)
    weight:       float        # prior probability of this branch (0..1)
    fact_count:   int          # how many KG facts back this branch


func make_branch(context_vec, weight, fact_count):
    return Branch(context_vec, weight, fact_count)


func make_concept(id_, name, vector, branches):
    return Concept(id_, name, vector, branches)


func concept_default_branch(c):
    # Single-branch concepts return their one branch; multi-branch
    # concepts return the highest-weight branch.  Caller picks
    # explicitly when context-aware disambiguation is needed.
    best = null
    best_w = -1.0
    for b in c.branches:
        if b.weight > best_w:
            best = b
            best_w = b.weight
    return best


# ---------------------------------------------------------------------
# Gate -- typed edge between two concepts.  Closed-vocabulary type_id
# from gate_types.sp.  Confidence is mining-time score; evidence is
# the number of corpus sources that supported it.
# ---------------------------------------------------------------------

struct Gate:
    id:           int          # u32 dense id
    type_id:      int          # gate-type vocabulary id (0..39 expected)
    src:          int          # concept id
    dst:          int          # concept id
    evidence:     int          # # of distinct sources
    confidence:   float        # 0..1
    context_tag:  int          # 0 = unconditional; >0 = neighborhood id


func make_gate(id_, type_id, src, dst, evidence, confidence, context_tag):
    return Gate(id_, type_id, src, dst, evidence, confidence, context_tag)


# ---------------------------------------------------------------------
# Algebra -- the whole structure.  Holds the concept and gate arrays
# plus the two indices the reasoner needs at hot-path speed:
#   - name_to_id : str  -> int    (concept lookup by name)
#   - by_src     : int  -> list   (gates outgoing from a concept)
#   - by_type    : int  -> list   (gates of a given type)
# ---------------------------------------------------------------------

struct Algebra:
    embedding_dim: int
    concepts:      list         # Concept[]
    gates:         list         # Gate[]
    name_to_id:    dict         # str -> int
    by_src:        dict         # int (as str)  -> list of gate ids
    by_type:       dict         # int (as str)  -> list of gate ids


func make_empty_algebra(embedding_dim):
    return Algebra(embedding_dim, [], [], {}, {}, {})


# ---------------------------------------------------------------------
# Algebra-level operations -- mutate in place
# ---------------------------------------------------------------------

func algebra_add_concept(alg, name, vector):
    new_id = len(alg.concepts)
    branches = [make_branch(vector, 1.0, 0)]
    c = make_concept(new_id, name, vector, branches)
    alg.concepts.append(c)
    alg.name_to_id[name] = new_id
    return c


func algebra_add_gate(alg, type_id, src, dst, evidence, confidence, context_tag):
    new_id = len(alg.gates)
    g = make_gate(new_id, type_id, src, dst, evidence, confidence, context_tag)
    alg.gates.append(g)
    # Index by src
    src_key = tostr(src)
    if alg.by_src.has(src_key):
        alg.by_src[src_key].append(new_id)
    else:
        alg.by_src[src_key] = [new_id]
    # Index by type
    type_key = tostr(type_id)
    if alg.by_type.has(type_key):
        alg.by_type[type_key].append(new_id)
    else:
        alg.by_type[type_key] = [new_id]
    return g


# Build and return a reverse index: dst_id (as str) -> list of gate ids.
# Called once; pass the result to algebra_gates_to for incoming lookups.

func algebra_build_by_dst(alg):
    result = {}
    for g in alg.gates:
        k = tostr(g.dst)
        if result.has(k):
            result[k].append(g.id)
        else:
            result[k] = [g.id]
    return result


# Reverse lookup: all gates pointing TO concept_id.
# Pass a by_dst dict built with algebra_build_by_dst.

func algebra_gates_to(alg, by_dst, concept_id):
    dst_key = tostr(concept_id)
    if by_dst.has(dst_key):
        ids = by_dst[dst_key]
        out = []
        for gid in ids:
            out.append(alg.gates[gid])
        return out
    return []


# Pre-filtered gates from a concept: only those with confidence >= min_conf.
# Use min_conf=0.01 to keep verb-pattern+manual gates, drop noisy window gates.

func algebra_strong_gates_from(alg, concept_id, min_conf):
    src_key = tostr(concept_id)
    if alg.by_src.has(src_key) == false:
        return []
    ids = alg.by_src[src_key]
    out = []
    for gid in ids:
        g = alg.gates[gid]
        if g.confidence >= min_conf:
            out.append(g)
    return out


# Add or strengthen an existing gate using evidence-weighted confidence.
# Dedup uses by_src scan (avg 4 gates/source = O(1) in practice).

func algebra_merge_gate(alg, type_id, src, dst, new_ev, new_conf, ctx):
    src_key = tostr(src)
    if alg.by_src.has(src_key):
        src_gate_ids = alg.by_src[src_key]
        gii = 0
        while gii < len(src_gate_ids):
            gid = src_gate_ids[gii]
            g = alg.gates[gid]
            if g.type_id == type_id and g.dst == dst:
                merged_ev = g.evidence + new_ev
                merged_conf = g.confidence
                if merged_ev > 0:
                    merged_conf = (g.confidence * g.evidence + new_conf * new_ev) / (merged_ev * 1.0)
                alg.gates[gid].evidence = merged_ev
                alg.gates[gid].confidence = merged_conf
                return alg.gates[gid]
            gii = gii + 1
    return algebra_add_gate(alg, type_id, src, dst, new_ev, new_conf, ctx)


func algebra_concept_by_name(alg, name):
    if alg.name_to_id.has(name):
        cid = alg.name_to_id[name]
        return alg.concepts[cid]
    return null


func algebra_gates_from(alg, concept_id):
    src_key = tostr(concept_id)
    if alg.by_src.has(src_key):
        ids = alg.by_src[src_key]
        out = []
        for gid in ids:
            out.append(alg.gates[gid])
        return out
    return []


func algebra_summary(alg):
    print("Algebra:")
    print("  embedding_dim:", alg.embedding_dim)
    print("  concepts:    ", len(alg.concepts))
    print("  gates:       ", len(alg.gates))
    print("  by_src keys: ", len(alg.by_src))
    print("  by_type keys:", len(alg.by_type))

# ===== PERSISTENCE ====================================



# ---------------------------------------------------------------------
# Buffer helpers -- build a SPECTRA list of bytes-handles, then
# concatenate at the end with a single allocation.
# ---------------------------------------------------------------------

func _append_packed(buf_list, fmt, values):
    buf_list.append(bytes.pack(fmt, values))


func _concat_buffers(buf_list):
    # Compute total length, allocate one bytes buffer, copy in.
    total = 0
    for b in buf_list:
        total = total + bytes.blen(b)
    out = bytes.buffer(total)
    off = 0
    for b in buf_list:
        n = bytes.blen(b)
        bytes.byte_copy(out, off, b, 0, n)
        off = off + n
    return out


# ---------------------------------------------------------------------
# Save the algebra to a binary file.  Returns number of bytes written.
# ---------------------------------------------------------------------

func save_algebra(a, path):
    D = a.embedding_dim
    n_concepts = len(a.concepts)
    n_gates    = len(a.gates)

    parts = []

    # Header
    magic = algebra_magic()
    _append_packed(parts, "<BBBB", magic)
    # Format changed from "<HHII>" to "<HIII>" - version stays H (uint16 is
    # plenty for a version number), D is now I.  Total header unchanged at 14
    # bytes (4 magic + 2 version + 4 dim + 4 n_concepts + 4 n_gates = 18 - wait,
    # recalculate: <BBBB>=4, <HIII>=2+4+4+4=14, total=18 bytes).
    _append_packed(parts, "<HIII",
                    [algebra_version(), D, n_concepts, n_gates])

    # Concept blocks
    for c in a.concepts:
        name_bytes = bytes.from_str(c.name)
        name_len   = bytes.blen(name_bytes)
        _append_packed(parts, "<IH", [c.id, name_len])
        parts.append(name_bytes)
        _append_packed(parts, "<H", [len(c.branches)])
        for br in c.branches:
            _append_packed(parts, "<fI", [br.weight, br.fact_count])
            parts.append(_f32arr_as_bytes(br.context_vec, D))
        parts.append(_f32arr_as_bytes(c.vector, D))

    # Gate blocks
    for g in a.gates:
        _append_packed(parts, "<IHIIIfH",
                        [g.id, g.type_id, g.src, g.dst,
                         g.evidence, g.confidence, g.context_tag])

    full = _concat_buffers(parts)
    bytes.write_file(path, full)
    return bytes.blen(full)


# ---------------------------------------------------------------------
# Load the algebra from a binary file.  Rebuilds indices on the fly.
# ---------------------------------------------------------------------

func load_algebra(path):
    raw = bytes.read_file(path)
    off = 0

    # Header
    magic = []
    i = 0
    while i < 4:
        magic.append(bytes.byte_at(raw, off + i))
        i = i + 1
    off = off + 4
    expected = algebra_magic()
    if magic[0] != expected[0] or magic[1] != expected[1] or magic[2] != expected[2] or magic[3] != expected[3]:
        raise "algebra magic mismatch -- not a .spec file"

    hdr = bytes.unpack("<HIII", _slice(raw, off, 14))
    off = off + 14
    version       = hdr[0]
    D             = hdr[1]
    n_concepts    = hdr[2]
    n_gates       = hdr[3]
    if version != algebra_version():
        raise "algebra version mismatch"

    a = make_empty_algebra(D)

    # Concept blocks
    ci = 0
    while ci < n_concepts:
        hdr_c = bytes.unpack("<IH", _slice(raw, off, 6))
        off = off + 6
        c_id     = hdr_c[0]
        name_len = hdr_c[1]
        name = _bytes_to_str(raw, off, name_len)
        off = off + name_len
        n_branches = bytes.unpack("<H", _slice(raw, off, 2))[0]
        off = off + 2
        branches = []
        bi = 0
        while bi < n_branches:
            br_hdr = bytes.unpack("<fI", _slice(raw, off, 8))
            off = off + 8
            ctx_vec = _bytes_to_f32arr(raw, off, D)
            off = off + (D * 4)
            branches.append(make_branch(ctx_vec, br_hdr[0], br_hdr[1]))
            bi = bi + 1
        vector = _bytes_to_f32arr(raw, off, D)
        off = off + (D * 4)
        c = make_concept(c_id, name, vector, branches)
        a.concepts.append(c)
        a.name_to_id[name] = c_id
        ci = ci + 1

    # Gate blocks
    gi = 0
    while gi < n_gates:
        gfields = bytes.unpack("<IHIIIfH", _slice(raw, off, 24))
        off = off + 24
        g = make_gate(gfields[0], gfields[1], gfields[2], gfields[3],
                          gfields[4], gfields[5], gfields[6])
        a.gates.append(g)
        src_key  = tostr(g.src)
        type_key = tostr(g.type_id)
        if a.by_src.has(src_key):
            a.by_src[src_key].append(g.id)
        else:
            a.by_src[src_key] = [g.id]
        if a.by_type.has(type_key):
            a.by_type[type_key].append(g.id)
        else:
            a.by_type[type_key] = [g.id]
        gi = gi + 1

    return a


# ---------------------------------------------------------------------
# Helpers: byte<->string and byte<->f32arr
# ---------------------------------------------------------------------

func _bytes_to_str(raw, off, length):
    # Reconstruct a string from `length` bytes starting at `off`.
    return bytes.to_str(raw, off, length)


func _slice(raw, off, n):
    # Copy `n` bytes from `raw` starting at `off` into a new bytes buffer.
    b = bytes.buffer(n)
    bytes.byte_copy(b, 0, raw, off, n)
    return b


func _f32arr_as_bytes(arr, D):
    # Re-pack a bytes.f32arr as a raw bytes buffer of length D*4.
    # Element-by-element pack into a single buffer using byte_copy.
    out = bytes.buffer(D * 4)
    i = 0
    while i < D:
        val = bytes.get(arr, i)
        packed = bytes.pack("<f", [val])
        bytes.byte_copy(out, i * 4, packed, 0, 4)
        i = i + 1
    return out


func _bytes_to_f32arr(raw, off, D):
    arr = bytes.f32arr(D)
    i = 0
    while i < D:
        val = bytes.unpack("<f", _slice(raw, off + i * 4, 4))[0]
        bytes.set(arr, i, val)
        i = i + 1
    return arr
