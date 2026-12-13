"""One k-of-n rule for the whole tool chain (V3.3 stage E, S32-05).

Three-valued (Kleene) values: F = 0, U = 1, T = 2. `kofn(k, values)` is T when at least k operands
are T, F when even counting every U as T fewer than k could be, otherwise U. It is used by the
structural what-if (G, availability), the failure propagation graph (P, gates), the consumer
status in Intelligence and the temporal contract language (kofn(...)).
"""
F, U, T = 0, 1, 2


def kofn(k, values):
    values = list(values)
    if not 0 <= k <= len(values):
        raise ValueError("kofn needs 0 <= k <= n")
    true = sum(v == T for v in values)
    maybe = sum(v == U for v in values)
    return T if true >= k else (F if true + maybe < k else U)


def quorum(count, minimum, total):
    """Support level of a node needing `minimum` of `total` inputs, `count` of which are known
    available: BELOW (kofn false), REDUCED (held, redundancy used), FULL."""
    held = kofn(minimum, [T] * count + [F] * (total - count))
    return "BELOW" if held != T else "REDUCED" if count < total else "FULL"


def failure_threshold(min_available, inputs):
    """A node needing `min_available` of `inputs` fails once inputs - min_available + 1 have failed."""
    return inputs - min_available + 1
