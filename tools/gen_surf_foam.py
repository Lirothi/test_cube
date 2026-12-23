"""gen_surf_foam.py [out.png] [--preview file.png]: the surf's foam texture (textures/ocean/SurfFoam.png), ours.

One seamless 1024^2 RGBA8 image, linear data, read by ocean_surface_surf_sim.hlsli SurfFoamCoverage over kSurfFoamTile
metres of water. The surf's foam is not the wake's (tools/gen_wake_foam.py): photographs from above show a SHEET with
rounded holes of every size; they grow and meet until a net with lumps at its knots is left, and that lets go last. The
wake's cells are even and thin into long threads.

So the foam is made the way it forms. Bubbles float on a surface that wells up in some places and sinks in others: where
it wells up they are pushed off and a hole opens, where it sinks they gather into a thick, lumpy rim. 1536^2 bubbles start
nearly even and ride a few such flows one after another (each part gradient -- it opens and gathers -- and part curl --
it bends, little of it: much curl draws the holes out into streaks), the small ones first, so that the big holes stretch the
small ones round their rims; the last, finest one frays the edges.

  R  the LACE: where the foam goes first as it thins, as a rank: a pixel is foam while the share of the water the foam
     covers is over its R. The rank is taken of the bubbles' density at three widths together (LACE): what is thick outlasts
     what is thin, and with little of the widest the rims between the holes hold together to the end. Flat histogram,
     stored GAUSSIANISED, 0.5 + z / 6 (Heitz & Neyret 2018), as the wake's.
  G  the foam's HEIGHT, 0..1: thick rims high, the thin sheet between them low. From the same bubbles, so the relief
     belongs to the lace and one fetch reads both.
  B  its slope along u, A along v: 0.5 + slope / (2 SLOPE_MAX), slope in heights per texture width.

Deterministic (a fixed seed), ~8 s. Needs numpy and Pillow."""
import os
import sys

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gen_wake_foam import inverse_normal_cdf, rank_uniform  # noqa: E402

N = 1024
BUBBLES = 1536  # a side
SEED = 7
SLOPE_MAX = 80.0  # heights per texture width at the encoding's ends -- MUST MATCH kSurfFoamSlopeMax in the shader
# The flows, in turn: the finest and the coarsest cell (cycles a tile), how far a bubble rides (tiles, rms), the steps.
FLOWS = ((20, 50, 0.005, 4), (9, 18, 0.012, 7), (4, 9, 0.018, 8), (30, 110, 0.0012, 2))
SWIRL = 0.35  # the curl part's share of the gradient part
LACE = (0.9, 0.8, 0.2)  # the density at three widths, fine to wide: more of the wide = rags, more of the fine = a net

FREQ = np.fft.fftfreq(N) * N
FX, FY = np.meshgrid(FREQ, FREQ, indexing="ij")
RADIUS = np.sqrt(FX * FX + FY * FY)


def spectral_noise(rng, beta, lo, hi):
    envelope = np.where((RADIUS >= lo) & (RADIUS <= hi), 1.0 / np.maximum(RADIUS, 1.0) ** beta, 0.0)
    field = np.fft.ifft2(np.fft.fft2(rng.standard_normal((N, N))) * envelope).real
    field -= field.mean()
    return field / field.std()


def blur(field, sigma):
    """A seamless Gaussian, sigma in texels."""
    return np.fft.ifft2(np.fft.fft2(field) * np.exp(-2.0 * (np.pi * RADIUS / N * sigma) ** 2)).real


def gradient(field):
    spectrum = np.fft.fft2(field)
    return np.fft.ifft2(spectrum * 2j * np.pi * FX).real, np.fft.ifft2(spectrum * 2j * np.pi * FY).real


def cell_of(x, y):
    i = np.floor(x).astype(np.int64)
    j = np.floor(y).astype(np.int64)
    return i, j, x - i, y - j


def sample(field, x, y):
    """Bilinear, wrapped; x, y in texels."""
    i, j, a, b = cell_of(x, y)
    i0, j0, i1, j1 = i % N, j % N, (i + 1) % N, (j + 1) % N
    return (field[i0, j0] * (1 - a) + field[i1, j0] * a) * (1 - b) + (field[i0, j1] * (1 - a) + field[i1, j1] * a) * b


def deposit(x, y, weight):
    """How many bubbles lie on each texel, 1 = as many as at the start."""
    i, j, a, b = cell_of(x, y)
    out = np.zeros(N * N)
    for di, wa in ((0, 1 - a), (1, a)):
        for dj, wb in ((0, 1 - b), (1, b)):
            k = ((i + di) % N) * N + (j + dj) % N
            out += np.bincount(k.ravel(), (weight * wa * wb).ravel(), N * N)
    return out.reshape(N, N) * (N * N) / (BUBBLES * BUBBLES)


def build():
    rng = np.random.default_rng(SEED)
    u = np.arange(BUBBLES) * N / BUBBLES
    x, y = np.meshgrid(u, u, indexing="ij")
    x = x + rng.random(x.shape) * N / BUBBLES
    y = y + rng.random(y.shape) * N / BUBBLES
    weight = np.exp(0.35 * sample(spectral_noise(rng, 1.2, 2, 60), x, y))  # the breaker left more here, less there
    for lo, hi, reach, steps in FLOWS:
        opens_x, opens_y = gradient(spectral_noise(rng, 2.0, lo, hi))
        turns_x, turns_y = gradient(spectral_noise(rng, 2.0, lo, hi))
        vx = opens_x + SWIRL * turns_y
        vy = opens_y - SWIRL * turns_x
        step = reach * N / np.sqrt((vx * vx + vy * vy).mean()) / steps
        for _ in range(steps):
            dx, dy = sample(vx, x, y), sample(vy, x, y)
            x, y = x + dx * step, y + dy * step
    density = deposit(x, y, weight)

    def thickness(sigma):
        return np.log(np.maximum(blur(density, sigma), 1.0e-3) + 0.05)

    fine, middle, wide = thickness(1.5), thickness(5.0), thickness(14.0)
    lace = rank_uniform(-(LACE[0] * fine + LACE[1] * middle + LACE[2] * wide))  # 0 on the thickest foam, 1 in the clearest water
    lace_gauss = np.clip(0.5 + inverse_normal_cdf(lace) / 6.0, 0.0, 1.0)

    # The height: the same thickness, its histogram flattened so that no single rim is a spike.
    height = rank_uniform(0.35 * middle + wide + 0.6 * thickness(9.0))
    height = np.clip(0.88 * blur(height, 2.5) + 0.12 * blur(rank_uniform(fine), 1.2), 0.0, 1.0)
    slope_u = (np.roll(height, -1, 0) - np.roll(height, 1, 0)) * (N * 0.5)
    slope_v = (np.roll(height, -1, 1) - np.roll(height, 1, 1)) * (N * 0.5)
    clipped = float(np.mean((np.abs(slope_u) > SLOPE_MAX) | (np.abs(slope_v) > SLOPE_MAX)))
    encode = lambda slope: np.clip(0.5 + slope / (2.0 * SLOPE_MAX), 0.0, 1.0)

    # Image rows are v, columns u: transpose from [u, v].
    rgba = np.stack([lace_gauss.T, height.T, encode(slope_u).T, encode(slope_v).T], -1)
    return (np.clip(rgba, 0.0, 1.0) * 255.0 + 0.5).astype(np.uint8), lace, clipped


def main():
    args = sys.argv[1:]
    preview = None
    if "--preview" in args:
        at = args.index("--preview")
        preview = args[at + 1]
        del args[at:at + 2]
    out = args[0] if args else os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "textures", "ocean", "SurfFoam.png")
    rgba, lace, clipped = build()
    Image.fromarray(rgba, "RGBA").save(out)
    print(f"wrote {os.path.normpath(out)}: lace mean {lace.mean():.3f}, slopes clipped {clipped * 100.0:.2f} %")
    if preview:
        # What the water shows at six shares, white = foam.
        strip = [np.clip((share - lace.T) / 0.06 + 0.5, 0.0, 1.0) for share in (0.85, 0.65, 0.45, 0.3, 0.18, 0.09)]
        Image.fromarray((np.concatenate(strip, 1) * 255.0).astype(np.uint8), "L").resize((6 * 512, 512), Image.LANCZOS).save(preview)


if __name__ == "__main__":
    main()
