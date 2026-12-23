r"""Generates the spray's sprite atlases (white RGB, coverage in alpha), our own: no licence to track.
- spray_drops.png: 4x4 cells of 256 px, each a clump of a torn sheet of water: threads that bead and break, hundreds of
  small crisp drops, most of them a few mm (a cell is drawn 0.5 to 1.1 m across), and the haze of those too small to see
  between them. Long along the cell's vertical (the quad's long axis follows the velocity, particles.hlsl). Until 2026-12-23
  a clump was 60 soft blobs of 4 to 8 cm: a brush's strokes, not water.
- spray_mist.png: 2x2 cells of 256 px, soft fbm puffs with ragged edges.
python tools/gen_spray_atlas.py textures/particles  (seeded: the same files every run)"""
import os
import sys

import numpy as np
from PIL import Image

out = sys.argv[1]
os.makedirs(out, exist_ok=True)
rng = np.random.default_rng(20261108)
C = 256
yy, xx = np.mgrid[0:C, 0:C].astype(np.float32)


def drop(img, cx, cy, r, stretch, a):
    # A drop with an edge: a disc `r` px in radius, `stretch` times longer along the vertical, one pixel of falloff.
    ry = r * stretch
    x0, x1 = int(max(cx - r - 2, 0)), int(min(cx + r + 3, C))
    y0, y1 = int(max(cy - ry - 2, 0)), int(min(cy + ry + 3, C))
    if x0 >= x1 or y0 >= y1:
        return
    d = np.sqrt(((xx[y0:y1, x0:x1] - cx) / r) ** 2 + ((yy[y0:y1, x0:x1] - cy) / ry) ** 2)
    g = a * np.clip((1.0 - d) * r + 0.5, 0.0, 1.0) * min(r / 0.5, 1.0)
    img[y0:y1, x0:x1] = 1.0 - (1.0 - img[y0:y1, x0:x1]) * (1.0 - g)


def drops_cell():
    img = np.zeros((C, C), np.float32)
    # The clots the sheet has torn into: everything gathers round them, a few big, most small.
    clots = [(rng.normal(C * 0.5, C * 0.11), rng.normal(C * 0.46, C * 0.16), rng.uniform(0.35, 1.0)) for _ in range(rng.integers(5, 9))]
    weight = np.array([c[2] for c in clots]) ** 2
    weight /= weight.sum()
    # The haze: drops under a pixel, thick at the clots, torn by the noise.
    haze = np.zeros((C, C), np.float32)
    for cx, cy, s in clots:
        haze += s * np.exp(-0.5 * (((xx - cx) / (C * 0.065 * s + 5.0)) ** 2 + ((yy - cy) / (C * 0.13 * s + 8.0)) ** 2))
    img = np.clip(haze, 0.0, 1.0) * np.clip(fbm(32) * 2.6 - 0.85, 0.0, 1.0) * 0.6
    # Threads: a line that wanders, thins, and beads where it is about to break.
    for _ in range(rng.integers(5, 10)):
        cx, cy, s = clots[rng.choice(len(clots), p=weight)]
        x = cx + rng.normal(0.0, C * 0.03)
        y = cy - rng.uniform(0.05, 0.2) * C
        lean = rng.normal(0.0, 0.16)
        bend = rng.normal(0.0, 0.004)
        width = rng.uniform(0.7, 1.8)
        phase = rng.uniform(0.0, 6.28)
        steps = int(rng.uniform(0.12, 0.4) * C)
        for k in range(steps):
            t = k / steps
            bead = 0.5 + 0.5 * np.sin(phase + k * 0.33 + 1.3 * np.sin(k * 0.071 + phase))
            if bead < 0.75 * t:  # it breaks more toward its end
                continue
            drop(img, x, y, width * (1.0 - 0.45 * t) * (0.45 + 0.85 * bead), 1.2, 0.65)
            lean += bend + rng.normal(0.0, 0.05) - 0.03 * lean
            x += lean
            y += 1.0
    # The drops: sizes by a power law (many of a pixel, a few of five), the bigger the nearer to their clot.
    for _ in range(rng.integers(520, 900)):
        cx, cy, s = clots[rng.choice(len(clots), p=weight)]
        r = min(0.55 * (1.0 - rng.random()) ** -0.5, 3.2)
        far = rng.exponential(0.06) * C / (0.7 + 0.3 * r) + 3.0
        angle = rng.uniform(0.0, 6.2831853)
        drop(img, cx + far * np.cos(angle), cy + 1.9 * far * np.sin(angle), r, rng.uniform(1.0, 2.2), rng.uniform(0.6, 1.0))
    # The cell's edge fades to nothing (no square cut by the quad).
    edge = np.clip(np.minimum(np.minimum(xx, C - 1 - xx), np.minimum(yy, C - 1 - yy)) / 14.0, 0.0, 1.0)
    return np.clip(img * edge, 0.0, 1.0)


def fbm(scale, octaves=5):
    acc = np.zeros((C, C), np.float32)
    amp = 1.0
    total = 0.0
    for o in range(octaves):
        n = C // scale * (2 ** o)
        n = max(n, 2)
        grid = rng.random((n + 1, n + 1)).astype(np.float32)
        img = Image.fromarray((grid * 255).astype(np.uint8)).resize((C, C), Image.BICUBIC)
        acc += amp * (np.asarray(img, np.float32) / 255.0)
        total += amp
        amp *= 0.5
    return acc / total


def mist_cell():
    r = np.sqrt((xx - C * 0.5) ** 2 + (yy - C * 0.5) ** 2) / (C * 0.5)
    noise = fbm(64)
    shape = np.clip(1.0 - r * (0.8 + 0.6 * noise), 0.0, 1.0)
    a = shape ** 1.5 * (0.55 + 0.45 * fbm(32))
    return np.clip(a, 0.0, 1.0)


def atlas(cells, cols, rows, name):
    a = np.zeros((rows * C, cols * C), np.float32)
    for i, cell in enumerate(cells):
        cx, cy = i % cols, i // cols
        a[cy * C:(cy + 1) * C, cx * C:(cx + 1) * C] = cell
    rgba = np.zeros((rows * C, cols * C, 4), np.uint8)
    rgba[..., 0:3] = 255
    rgba[..., 3] = (a * 255.0 + 0.5).astype(np.uint8)
    Image.fromarray(rgba, "RGBA").save(os.path.join(out, name))
    print(name, rgba.shape, "mean alpha %.3f" % (a.mean()))


atlas([drops_cell() for _ in range(16)], 4, 4, "spray_drops.png")
rng = np.random.default_rng(20261108)  # its own draws: the mist does not follow a change of the drops
atlas([mist_cell() for _ in range(4)], 2, 2, "spray_mist.png")
