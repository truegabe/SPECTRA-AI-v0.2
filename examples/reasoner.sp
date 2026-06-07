# Algebra Gate -- Phase 5: Compositional Reasoner
#
# Beam search over the algebra graph.  Given a starting concept,
# explores outgoing gates up to max_depth, scoring each path by
# (gate confidence/strength) × (path-length penalty), pruning paths
# below floor, keeping the top beam_width at each depth, and
# returning the top_k paths overall.
#
# The reasoner is pure: no imports.  The outer script passes the
# algebra (an `Algebra` struct from algebra.sp) directly and the
# reasoner reads its fields by name.  This sidesteps the SPECTRA
# double-import issue.
#
# Scoring uses gate.confidence as the primary signal.  The outer
# script should build the algebra with ledger-derived confidence
# values (strength × trust) before calling reason.  When embeddings
# land (post-MVP), the score formula becomes:
#
#   score = product over gates of (
#       gate_strength × gate_trust ×
#       cos(question_vec, gate.type_vec) ×
#       depth_penalty(depth)
#   )
#
# For MVP, gate_strength × gate_trust × depth_penalty.  Question
# alignment is plugged in by the outer caller (the Reasoner becomes
# question-aware via the per-call scoring overrides described below).


# ---------------------------------------------------------------------
# Config + path record
# ---------------------------------------------------------------------

struct ReasonerConfig:
    max_depth:      int        # maximum hops to walk
    beam_width:     int        # candidates kept per depth level
    top_k:          int        # final results returned
    prune_floor:    float      # paths below this score are dropped
    depth_decay:    float      # multiplier per hop (default 0.85)


func make_default_config():
    return ReasonerConfig(100, 10000, 100, 0.0, 0.85)


# A reasoned path: chain of concept ids visited and gate type ids
# traversed, plus a final score.  path_concepts[0] is the start;
# path_concepts[-1] is the destination.  path_types[i] is the gate
# type traversed from path_concepts[i] to path_concepts[i+1].
struct ReasonPath:
    path_concepts:  list       # list of concept ids
    path_types:     list       # list of gate type ids
    score:          float


func make_path(start_id):
    return ReasonPath([start_id], [], 1.0)


# ---------------------------------------------------------------------
# Internal: build a child path by extending an existing one.
# ---------------------------------------------------------------------

func _extend_path(p, dst_id, type_id, weight, decay):
    new_concepts = []
    for c in p.path_concepts:
        new_concepts.append(c)
    new_concepts.append(dst_id)

    new_types = []
    for t in p.path_types:
        new_types.append(t)
    new_types.append(type_id)

    new_score = p.score * weight * decay
    return ReasonPath(new_concepts, new_types, new_score)


# ---------------------------------------------------------------------
# Internal: has this path already visited the given concept?
# Prevents trivial cycles (dog -> mammal -> dog -> mammal -> ...)
# ---------------------------------------------------------------------

func _has_visited(p, cid):
    for c in p.path_concepts:
        if c == cid:
            return true
    return false


# ---------------------------------------------------------------------
# Internal: collect outgoing gates from a concept.
# Returns list of [type_id, dst_id, confidence] tuples.
# ---------------------------------------------------------------------

func _gates_from(algebra, concept_id):
    out = []
    src_key = tostr(concept_id)
    if algebra.by_src.has(src_key) == false:
        return out
    ids = algebra.by_src[src_key]
    for gid in ids:
        g = algebra.gates[gid]
        out.append([g.type_id, g.dst, g.confidence])
    return out


# ---------------------------------------------------------------------
# Internal: sort a list of paths by score descending.
# Selection sort; expected list size <= beam_width (small).
# ---------------------------------------------------------------------

func _sort_by_score_desc(paths):
    i = 0
    n = len(paths)
    while i < n:
        j = i + 1
        while j < n:
            if paths[j].score > paths[i].score:
                tmp = paths[i]
                paths[i] = paths[j]
                paths[j] = tmp
            j = j + 1
        i = i + 1


# ---------------------------------------------------------------------
# Internal: trim a path list to top N by score.
# ---------------------------------------------------------------------

func _trim_to(paths, max_n):
    _sort_by_score_desc(paths)
    out = []
    i = 0
    while i < len(paths) and i < max_n:
        out.append(paths[i])
        i = i + 1
    return out


# ---------------------------------------------------------------------
# Main: reason from a starting concept.
#
# algebra        : an Algebra struct (has .by_src, .gates fields)
# start_id       : starting concept id
# config         : ReasonerConfig
# weight_override: dict from "src|type|dst" -> float, or null.  When
#                  set, replaces gate.confidence for that gate (used to
#                  inject ledger strength*trust per-call without
#                  mutating the algebra)
#
# Returns: list of ReasonPath, sorted by score descending, up to
# config.top_k entries.
# ---------------------------------------------------------------------

func reason(algebra, start_id, config, weight_override):
    # All paths reaching any concept at any depth are eligible for
    # the final ranking.  Depth-0 paths (just the start concept) are
    # excluded -- you want gates, not the bare start.
    all_terminals = []

    # Current beam: paths to expand on the next iteration.
    beam = [make_path(start_id)]

    depth = 0
    while depth < config.max_depth:
        if len(beam) == 0:
            depth = config.max_depth
            continue
        next_beam = []
        decay = math_pow(config.depth_decay, depth + 1)
        for p in beam:
            # Find frontier concept and expand
            cur_idx = len(p.path_concepts) - 1
            cur_id = p.path_concepts[cur_idx]
            gates = _gates_from(algebra, cur_id)
            for g in gates:
                gtype = g[0]
                dst   = g[1]
                conf  = g[2]
                # Override the confidence with a ledger-supplied weight
                # when the caller provided one.
                if weight_override != null:
                    k = tostr(cur_id) + "|" + tostr(gtype) + "|" + tostr(dst)
                    if weight_override.has(k):
                        conf = weight_override[k]
                # Avoid trivial cycles
                if _has_visited(p, dst):
                    continue
                child = _extend_path(p, dst, gtype, conf, decay)
                if child.score < config.prune_floor:
                    continue
                next_beam.append(child)
                all_terminals.append(child)
        # Trim beam to beam_width
        next_beam = _trim_to(next_beam, config.beam_width)
        beam = next_beam
        depth = depth + 1

    return _trim_to(all_terminals, config.top_k)


# ---------------------------------------------------------------------
# Tiny local math.pow that works on int + float; the reasoner stays
# import-free.
# ---------------------------------------------------------------------

func math_pow(base, exp):
    # exp is an integer >= 0 in our caller; iterative.
    result = 1.0
    i = 0
    while i < exp:
        result = result * base
        i = i + 1
    return result


# ---------------------------------------------------------------------
# Pretty-print a path using a name-resolution callback so the outer
# script can map ids to display strings.
# ---------------------------------------------------------------------

func path_str(p, name_of_concept, name_of_type):
    if len(p.path_concepts) == 0:
        return "<empty>"
    out = name_of_concept(p.path_concepts[0])
    i = 0
    while i < len(p.path_types):
        out = out + "  -" + name_of_type(p.path_types[i]) + "->  " + name_of_concept(p.path_concepts[i + 1])
        i = i + 1
    return out + "   (score: " + tostr(p.score) + ")"
