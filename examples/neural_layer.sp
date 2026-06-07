# neural_layer.sp -- Step 5: In-session neural pattern layer
#
# Trains a 9→9→9 network on (src_vec_9 → dst_vec_9) gate pairs.
# Specton states are 0-9 so max layer size = 9.
# Uses first 9 dims of the 16-dim concept vectors.
# Predicts: given a concept's signature, which type of concept does it connect to?

import neural
import bytes
import math
# NOTE: no `import algebra` -- outer script passes algebra as argument (avoids double-import)


N = 9   # dimensions used (must be <= 9 for Specton state encoding)

func toint_clamp9(x):
    v = toint(x)
    if v < 0:
        return 0
    if v > 9:
        return 9
    return v

func vec9_to_specton_row(v_bytes, row_idx, mat):
    i = 0
    while i < N:
        sv = bytes.get(v_bytes, i)
        state = toint_clamp9(toint((sv + 1.0) * 4.5))
        mat.set(row_idx, i, gaussian(state, 1.0))
        i = i + 1

func train_neural_layer(a, min_conf, epochs, learn_rate):
    samples_src = []
    samples_dst = []

    for g in a.gates:
        if g.confidence < min_conf:
            continue
        if g.src >= len(a.concepts) or g.dst >= len(a.concepts):
            continue
        src_c = a.concepts[g.src]
        # Skip zero vectors
        mag = 0.0
        k = 0
        while k < N:
            v = bytes.get(src_c.vector, k)
            mag = mag + v * v
            k = k + 1
        if mag <= 0.0:
            continue
        samples_src.append(g.src)
        samples_dst.append(g.dst)

    n = len(samples_src)
    if n < 1:
        return null

    # Build 9→9→9 network
    sz = zeros(3)
    sz.set(0, ~{9:1.0}~)
    sz.set(1, ~{9:1.0}~)
    sz.set(2, ~{9:1.0}~)
    net = neural_create(sz, learn_rate)

    inp = zeros([n, N])
    tgt = zeros([n, N])
    si = 0
    while si < n:
        vec9_to_specton_row(a.concepts[samples_src[si]].vector, si, inp)
        vec9_to_specton_row(a.concepts[samples_dst[si]].vector, si, tgt)
        si = si + 1

    neural_train(net, inp, tgt, epochs)
    return net

func predict_next_vec(net, v_bytes):
    # Given a concept vector, predict what kind of concept it leads to.
    # Returns a 9-dim f32arr as the predicted "resonance target".
    if net == null:
        return null
    mat = zeros([1, N])
    vec9_to_specton_row(v_bytes, 0, mat)
    out = neural_predict(net, mat)
    result = []
    i = 0
    while i < N:
        sp = out.get(0, i)
        result.append((sp.peak() * 1.0 - 4.5) / 4.5)
        i = i + 1
    return bytes.f32arr_from_list(result)
