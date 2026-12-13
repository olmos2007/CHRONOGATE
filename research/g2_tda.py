"""G2: topological data analysis against a spectral baseline.

Question: a periodic interference (for example a higher-priority task every P frames) adds a small
periodic component to the latency signal. Does the H1 persistence of a sliding-window embedding
(SW1PerS) detect it better than the classical Fisher g statistic of the periodogram?

Windows of 256 frames; the period P is unknown, uniform in [8, 40) frames (non-integer); amplitude A in
units of the noise sigma; two shapes (sine, narrow pulse) and two noise models (gaussian, spiky).
Score = max H1 persistence (ripser, embedding dimension 16, delay 1, 96 greedy landmarks, after per-window robust scaling)
versus Fisher g = max periodogram ordinate / sum. Metric: ROC AUC on 200 positive and 200 negative
windows; the difference is tested with a paired bootstrap (2000 resamples). TDA is KEPT only if its
AUC is higher with the 99 % bootstrap interval of the difference above zero."""
import numpy as np

W = 256
DIM = 16


def window(rng, periodic, amp, shape, noise):
    k = np.arange(W)
    x = rng.standard_normal(W)
    if noise == "spiky":
        x += (rng.random(W) < 0.01) * rng.exponential(5.0, W)
    if periodic:
        p = rng.uniform(8, 40)
        ph = rng.uniform(0, 2 * np.pi)
        if shape == "sine":
            x += amp * np.sin(2 * np.pi * k / p + ph)
        else:   # pulse: one frame in each period, height scaled so the RMS equals amp / sqrt(2)
            frac = (k / p + ph / (2 * np.pi)) % 1.0
            x += (frac < 1.0 / p) * amp * np.sqrt(p / 2)
    return x


def robust(x):
    mu = np.median(x)
    s = 1.4826 * np.median(np.abs(x - mu)) or 1.0
    return (x - mu) / s


def fisher_g(x):
    x = x - x.mean()
    pg = np.abs(np.fft.rfft(x))[1:-1] ** 2
    return float(pg.max() / pg.sum())


def h1_persistence(x):
    from ripser import ripser
    z = robust(x)
    cloud = np.lib.stride_tricks.sliding_window_view(z, DIM)
    cloud = cloud - cloud.mean(axis=1, keepdims=True)
    nrm = np.linalg.norm(cloud, axis=1, keepdims=True)
    cloud = cloud / np.where(nrm == 0, 1, nrm)
    dgm = ripser(cloud, maxdim=1, n_perm=96)["dgms"][1]   # greedy landmark subsample
    return float((dgm[:, 1] - dgm[:, 0]).max()) if len(dgm) else 0.0


def auc(pos, neg):
    pos, neg = np.asarray(pos), np.asarray(neg)
    order = np.argsort(np.concatenate([pos, neg]), kind="stable")
    ranks = np.empty(len(order))
    ranks[order] = np.arange(1, len(order) + 1)
    return float((ranks[:len(pos)].sum() - len(pos) * (len(pos) + 1) / 2) / (len(pos) * len(neg)))


def run(n=200, seed=2000, settings=None):
    settings = settings or [(s, a, nz) for nz in ("gaussian", "spiky") for s in ("sine", "pulse")
                            for a in (0.5, 1.0)]
    out = {}
    for si, (shape, amp, noise) in enumerate(settings):
        rng = np.random.default_rng(seed + si)
        xs = [window(rng, i < n, amp, shape, noise) for i in range(2 * n)]
        tda = np.array([h1_persistence(x) for x in xs])
        fis = np.array([fisher_g(x) for x in xs])
        a_t, a_f = auc(tda[:n], tda[n:]), auc(fis[:n], fis[n:])
        b = np.random.default_rng(seed + 99)
        diffs = []
        for _ in range(2000):
            ip, ineg = b.integers(0, n, n), b.integers(n, 2 * n, n)
            diffs.append(auc(tda[ip], tda[ineg]) - auc(fis[ip], fis[ineg]))
        lo, hi = np.quantile(diffs, [0.005, 0.995])
        out[f"{shape}:{amp}:{noise}"] = {"auc_tda": a_t, "auc_fisher_g": a_f,
                                         "diff_ci99": [float(lo), float(hi)], "kept": bool(lo > 0)}
    return out
