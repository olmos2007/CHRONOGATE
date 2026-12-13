"""G5: a small diffusion model as a generator of realistic latency traces, against simple generators.

Use: synthetic traces for stress tests and fuzzing of the monitor. The "real" traces come from a
bursty two-state process (normal / congested, Markov switching; congested adds a mean shift and
spikes), cut into 32-frame segments in units of the normal sigma. 3000 training segments, 1000 held out.
Generators (each produces 1000 segments):
  iid        Gaussian with the training mean and variance;
  ar1        Gaussian AR(1) fitted to the training data;
  blocks     block bootstrap: 4 random 8-frame blocks from different training segments;
  diffusion  DDPM, 100 noise steps, MLP 32+16 -> 128 -> 128 -> 32 (numpy, Adam, 6000 steps).
Metrics against the held-out segments: MMD^2 (RBF kernel, median-heuristic bandwidth) and the absolute
error of four statistics (spike rate |x| > 4, lag-1 autocorrelation, 95th percentile, fraction of
segments with a burst of >= 4 consecutive frames above 2). Memorisation: median distance from each
generated segment to its nearest training segment, relative to that of held-out segments.
diffusion is KEPT if its MMD^2 is below every baseline's in a 200-resample bootstrap at the 99 % level
and it does not memorise (relative nearest-neighbour distance >= 0.9)."""
import math

import numpy as np

L = 32


def bursty(rng, n_frames):
    x = np.empty(n_frames)
    state = 0
    for i in range(n_frames):
        if state == 0 and rng.random() < 0.01:
            state = 1
        elif state == 1 and rng.random() < 0.1:
            state = 0
        x[i] = rng.standard_normal() + (state * (2.5 + rng.exponential(2.0)))
    return x


def segments(rng, n):
    return bursty(rng, n * L).reshape(n, L)


# ---- diffusion -------------------------------------------------------------------------------------
T = 100
BETAS = np.linspace(1e-4, 0.05, T)
ALPHAS = 1 - BETAS
ABAR = np.cumprod(ALPHAS)


def temb(t):
    f = np.exp(-np.log(1000) * np.arange(8) / 8)
    a = t[:, None] * f[None, :]
    return np.concatenate([np.sin(a), np.cos(a)], 1)


class MLP:
    def __init__(self, rng, sizes):
        self.W = [rng.normal(0, math.sqrt(2 / a), (a, b)) for a, b in zip(sizes, sizes[1:])]
        self.b = [np.zeros(b) for b in sizes[1:]]
        self.m = [np.zeros_like(p) for p in self.W + self.b]
        self.v = [np.zeros_like(p) for p in self.W + self.b]
        self.k = 0

    def forward(self, x):
        self.h = [x]
        for i, (W, b) in enumerate(zip(self.W, self.b)):
            x = x @ W + b
            if i < len(self.W) - 1:
                x = np.where(x > 0, x, 0.01 * x)
            self.h.append(x)
        return x

    def step(self, grad, lr):
        gW, gb = [], []
        g = grad
        for i in reversed(range(len(self.W))):
            gW.insert(0, self.h[i].T @ g)
            gb.insert(0, g.sum(0))
            if i > 0:
                g = g @ self.W[i].T
                g = g * np.where(self.h[i] > 0, 1, 0.01)
        self.k += 1
        for j, (p, gp) in enumerate(zip(self.W + self.b, gW + gb)):
            self.m[j] = 0.9 * self.m[j] + 0.1 * gp
            self.v[j] = 0.999 * self.v[j] + 0.001 * gp * gp
            mh, vh = self.m[j] / (1 - 0.9 ** self.k), self.v[j] / (1 - 0.999 ** self.k)
            p -= lr * mh / (np.sqrt(vh) + 1e-8)


def train_diffusion(data, rng, steps=6000, batch=128, lr=1e-3):
    mu, sd = data.mean(), data.std()
    x0all = (data - mu) / sd
    net = MLP(rng, [L + 16, 128, 128, L])
    for s in range(steps):
        x0 = x0all[rng.integers(0, len(x0all), batch)]
        t = rng.integers(0, T, batch)
        eps = rng.standard_normal(x0.shape)
        xt = np.sqrt(ABAR[t])[:, None] * x0 + np.sqrt(1 - ABAR[t])[:, None] * eps
        pred = net.forward(np.concatenate([xt, temb(t.astype(float))], 1))
        net.step(2 * (pred - eps) / pred.size, lr * (0.1 if s > steps * 0.8 else 1))
    return net, mu, sd


def sample_diffusion(net, mu, sd, rng, n):
    x = rng.standard_normal((n, L))
    for t in reversed(range(T)):
        tt = np.full(n, float(t))
        eps = net.forward(np.concatenate([x, temb(tt)], 1))
        x = (x - BETAS[t] / np.sqrt(1 - ABAR[t]) * eps) / np.sqrt(ALPHAS[t])
        if t > 0:
            x += np.sqrt(BETAS[t]) * rng.standard_normal(x.shape)
    return x * sd + mu


# ---- baselines and metrics -------------------------------------------------------------------------
def gen_iid(train, rng, n):
    return rng.normal(train.mean(), train.std(), (n, L))


def gen_ar1(train, rng, n):
    x = train - train.mean()
    phi = float((x[:, 1:] * x[:, :-1]).sum() / (x[:, :-1] ** 2).sum())
    s = train.std() * math.sqrt(1 - phi * phi)
    out = np.empty((n, L))
    out[:, 0] = rng.normal(0, train.std(), n)
    for i in range(1, L):
        out[:, i] = phi * out[:, i - 1] + rng.normal(0, s, n)
    return out + train.mean()


def gen_blocks(train, rng, n):
    out = np.empty((n, L))
    for j in range(4):
        rows = rng.integers(0, len(train), n)
        starts = rng.integers(0, L - 8 + 1, n)
        out[:, 8 * j:8 * j + 8] = np.stack([train[r, s:s + 8] for r, s in zip(rows, starts)])
    return out


def mmd2(a, b, bw):
    def k(x, y):
        d = (x * x).sum(1)[:, None] + (y * y).sum(1)[None, :] - 2 * x @ y.T
        return np.exp(-d / (2 * bw * bw))
    return float(k(a, a).mean() + k(b, b).mean() - 2 * k(a, b).mean())


def stats(x):
    xc = x - x.mean(1, keepdims=True)
    burst = np.array([max((len(r) for r in "".join("1" if v > 2 else "0" for v in row).split("0")),
                          default=0) >= 4 for row in x])
    return {"spike_rate": float((np.abs(x) > 4).mean()),
            "lag1": float((xc[:, 1:] * xc[:, :-1]).sum() / (xc ** 2).sum()),
            "p95": float(np.quantile(x, 0.95)),
            "burst_fraction": float(burst.mean())}


def nn_dist(a, train):
    d = (a * a).sum(1)[:, None] + (train * train).sum(1)[None, :] - 2 * a @ train.T
    return float(np.median(np.sqrt(np.maximum(d.min(1), 0))))


def run(seed=5000, steps=6000):
    rng = np.random.default_rng(seed)
    train, held = segments(rng, 3000), segments(rng, 1000)
    gens = {"iid": gen_iid(train, rng, 1000), "ar1": gen_ar1(train, rng, 1000),
            "blocks": gen_blocks(train, rng, 1000)}
    net, mu, sd = train_diffusion(train, rng, steps=steps)
    gens["diffusion"] = sample_diffusion(net, mu, sd, rng, 1000)
    allx = np.concatenate([train[:500], held[:500]])
    d = np.sqrt(np.maximum((allx * allx).sum(1)[:, None] + (allx * allx).sum(1)[None, :] - 2 * allx @ allx.T, 0))
    bw = float(np.median(d[d > 0]))
    ref_stats = stats(held)
    ref_nn = nn_dist(held, train)
    out = {"bandwidth": bw, "held_out_stats": ref_stats, "generators": {}}
    boot = {k: [] for k in gens}
    b = np.random.default_rng(seed + 1)
    for _ in range(200):
        ih = b.integers(0, 1000, 500)
        for k, g in gens.items():
            boot[k].append(mmd2(g[b.integers(0, 1000, 500)], held[ih], bw))
    for k, g in gens.items():
        st = stats(g)
        out["generators"][k] = {"mmd2": mmd2(g, held, bw),
                                "stat_error": {s: abs(st[s] - ref_stats[s]) for s in st},
                                "nn_rel": nn_dist(g, train) / ref_nn}
    diff_ok = all(np.quantile(np.array(boot["diffusion"]) - np.array(boot[k]), 0.99) < 0
                  for k in ("iid", "ar1", "blocks"))
    out["kept"] = bool(diff_ok and out["generators"]["diffusion"]["nn_rel"] >= 0.9)
    return out
