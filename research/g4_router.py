"""G4: deterministic expert router and a mixture of experts against a plain classifier.

Question: after a degradation is detected, which kind is it (step, ramp, jitter)? This decides which
contract or calibration to blame, so it must be explainable.

Data: g_data latency traces (gaussian or spiky noise, chosen at random), a random change kind and
magnitude (step 0.5-2 sigma, ramp 20-100 us/s, jitter x1.3-2.5), analysed on the 300 frames after
the onset against the 500-frame warm-up reference.
Three experts, each a likelihood-ratio style statistic computed robustly:
  mean    |median shift| / (1.4826 MAD / sqrt(n)) with a 1.2533 efficiency factor;
  slope   |Theil-Sen slope| standardised by its permutation-free asymptotic error;
  scale   |log(MAD_after / MAD_ref)| / its asymptotic error.
Methods:
  router     deterministic nested tests: a slope statistic above 3.29 (p = 0.001) is a ramp,
             otherwise the larger of the mean and scale statistics names step or jitter. No training.
             (A first version, plain argmax of the three, is reported too: it misreads ramps.)
  logistic   baseline: multinomial logistic regression on 6 features (the three statistics and
             mean, slope, log variance ratio by least squares), trained on 600 traces.
  moe        mixture of experts: softmax gate over the same features choosing among 3 logistic
             experts, trained by gradient descent on the same 600 traces.
Test: 600 fresh traces. A method is KEPT if it is more accurate than logistic regression with an exact
McNemar p < 0.01."""
import math

import numpy as np

import g_data

KINDS = ("step", "ramp", "jitter")
WARM = 500
SPAN = 300


def sample(rng):
    kind = KINDS[int(rng.integers(3))]
    noise = ("gaussian", "spiky")[int(rng.integers(2))]
    if kind == "step":
        mag = rng.uniform(0.5, 2.0) * g_data.SIGMA_NS * (1 if rng.random() < 0.5 else -1)
    elif kind == "ramp":
        mag = rng.uniform(20_000, 100_000)
    else:
        mag = rng.uniform(1.3, 2.5)
    onset = WARM + int(rng.integers(0, 500))
    lat = g_data.latencies(rng, kind, onset, mag, noise).astype(float)
    return kind, lat[:WARM], lat[onset:onset + SPAN]


def theil_sen(y):
    n = len(y)
    i, j = np.triu_indices(n, 1)
    sel = np.random.default_rng(0).choice(len(i), 20000, replace=False)
    i, j = i[sel], j[sel]
    return float(np.median((y[j] - y[i]) / (j - i)))


def features(ref, post):
    mu = np.median(ref)
    s = 1.4826 * np.median(np.abs(ref - mu))
    z = (post - mu) / s
    n = len(z)
    t = np.arange(n) - (n - 1) / 2
    mean_stat = abs(np.median(z)) / (1.2533 / math.sqrt(n))
    slope = theil_sen(z)
    slope_stat = abs(slope) / (1.2533 * math.sqrt(12.0 / n ** 3))
    # remove the trend before judging the scale, so a ramp is not read as jitter
    detr = z - np.median(z) - slope * t
    mad_post = 1.4826 * np.median(np.abs(detr - np.median(detr)))
    scale_stat = abs(math.log(max(mad_post, 1e-9))) / (1.166 / math.sqrt(n))
    ls_slope = float(np.dot(t, z) / np.dot(t, t))
    resid = z - z.mean() - ls_slope * t
    return np.array([mean_stat, slope_stat, scale_stat, float(z.mean()), ls_slope * n,
                     math.log(max(resid.var(), 1e-9))])


SLOPE_Z = 3.29   # two-sided p = 0.001, fixed before the test set was drawn


def router_argmax(f):
    """First version: the largest statistic wins. Fails on ramps (a ramp also moves the median, and the
    mean statistic grows faster than the slope statistic); kept in the report as a negative result."""
    return int(np.argmax(f[:3]))


def router(f):
    """Nested tests, most specific first: a significant trend is a ramp; otherwise the larger of the
    location and scale statistics decides between step and jitter."""
    if f[1] > SLOPE_Z:
        return 1
    return 0 if f[0] >= f[2] else 2


def standardise(X, m=None, s=None):
    if m is None:
        m, s = X.mean(0), X.std(0) + 1e-9
    return (X - m) / s, m, s


def softmax(a):
    a = a - a.max(1, keepdims=True)
    e = np.exp(a)
    return e / e.sum(1, keepdims=True)


def train_logistic(X, y, steps=3000, lr=0.5, l2=1e-3):
    Xb = np.column_stack([X, np.ones(len(X))])
    W = np.zeros((Xb.shape[1], 3))
    Y = np.eye(3)[y]
    for _ in range(steps):
        P = softmax(Xb @ W)
        W -= lr * (Xb.T @ (P - Y) / len(X) + l2 * W)
    return lambda Z: np.argmax(np.column_stack([Z, np.ones(len(Z))]) @ W, 1)


def train_moe(X, y, experts=3, steps=4000, lr=0.3, l2=1e-3, seed=0):
    rng = np.random.default_rng(seed)
    Xb = np.column_stack([X, np.ones(len(X))])
    d = Xb.shape[1]
    G = rng.normal(0, 0.1, (d, experts))
    E = rng.normal(0, 0.1, (experts, d, 3))
    Y = np.eye(3)[y]
    for _ in range(steps):
        g = softmax(Xb @ G)                                   # n x k
        pe = np.stack([softmax(Xb @ E[k]) for k in range(experts)], 1)   # n x k x 3
        p = np.einsum("nk,nkc->nc", g, pe) + 1e-12
        # gradient of -log p_y
        py = (p * Y).sum(1)                                   # n
        pey = (pe * Y[:, None, :]).sum(2)                     # n x k
        r = g * pey / py[:, None]                             # posterior responsibility
        G -= lr * (Xb.T @ (g - r) / len(X) + l2 * G)
        for k in range(experts):
            E[k] -= lr * (Xb.T @ (r[:, k:k + 1] * (pe[:, k, :] - Y)) / len(X) + l2 * E[k])

    def predict(Z):
        Zb = np.column_stack([Z, np.ones(len(Z))])
        g = softmax(Zb @ G)
        pe = np.stack([softmax(Zb @ E[k]) for k in range(experts)], 1)
        return np.argmax(np.einsum("nk,nkc->nc", g, pe), 1)
    return predict


def mcnemar_p(b, c):
    n = b + c
    if n == 0:
        return 1.0
    k = min(b, c)
    return min(1.0, 2 * sum(math.comb(n, i) for i in range(k + 1)) / 2 ** n)


def dataset(n, seed):
    rng = np.random.default_rng(seed)
    X, y = [], []
    for _ in range(n):
        kind, ref, post = sample(rng)
        X.append(features(ref, post))
        y.append(KINDS.index(kind))
    return np.array(X), np.array(y)


def run(n_train=600, n_test=600, seed=4100):
    Xtr, ytr = dataset(n_train, seed)
    Xte, yte = dataset(n_test, seed + 1)
    Ztr, m, s = standardise(Xtr)
    Zte, _, _ = standardise(Xte, m, s)
    pred = {"router": np.array([router(f) for f in Xte]),
            "router_argmax": np.array([router_argmax(f) for f in Xte]),
            "logistic": train_logistic(Ztr, ytr)(Zte),
            "moe": train_moe(Ztr, ytr)(Zte)}
    ok = {k: v == yte for k, v in pred.items()}
    out = {"accuracy": {k: float(v.mean()) for k, v in ok.items()}, "per_kind": {}, "vs_logistic": {}}
    for k in KINDS:
        sel = yte == KINDS.index(k)
        out["per_kind"][k] = {m_: float(ok[m_][sel].mean()) for m_ in ok}
    for k in ("router", "router_argmax", "moe"):
        b = int((ok[k] & ~ok["logistic"]).sum())
        c = int((~ok[k] & ok["logistic"]).sum())
        p = mcnemar_p(b, c)
        out["vs_logistic"][k] = {"better": b, "worse": c, "p": p, "kept": bool(b > c and p < 0.01)}
    return out
