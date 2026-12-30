#!/usr/bin/env python3
"""Draw the blood, spark and cut-surface textures used when Dark Messiah data is absent.

Everything here is generated from noise, so the results are original work (CC0).
Run from the repository root; needs numpy and Pillow.
"""
from pathlib import Path

import numpy as np
from PIL import Image

OUT = Path(__file__).resolve().parents[1] / 'files/data-brutal/textures/brutal'
rng = np.random.default_rng(1411)


def noise(h, w, cells):
    small = rng.random((cells + 1, cells + 1)).astype(np.float32)
    return np.asarray(Image.fromarray(small, 'F').resize((w, h), Image.BICUBIC))


def fbm(h, w, cells=4, octaves=4):
    total = sum(noise(h, w, cells * 2 ** i) * 0.5 ** i for i in range(octaves))
    return total / sum(0.5 ** i for i in range(octaves))


def grid(h, w):
    y, x = np.mgrid[0:h, 0:w].astype(np.float32)
    return (x + 0.5) / w - 0.5, (y + 0.5) / h - 0.5


def step(lo, hi, v):
    t = np.clip((v - lo) / (hi - lo), 0, 1)
    return t * t * (3 - 2 * t)


def mix(a, b, t):
    return np.asarray(a, np.float32) * (1 - t[..., None]) + np.asarray(b, np.float32) * t[..., None]


def save(name, rgb, alpha=None):
    data = np.clip(rgb, 0, 255)
    if alpha is not None:
        data = np.dstack([data, np.clip(alpha, 0, 1) * 255])
    Image.fromarray(data.astype(np.uint8)).save(OUT / f'{name}.png', optimize=True)


def disc(x, y, cx, cy, r, soft=0.012):
    return 1 - step(r - soft, r + soft, np.hypot(x - cx, y - cy))


def splat(h, w, core, drops, spread, drop_size, wobble=0.5):
    x, y = grid(h, w)
    warp = (fbm(h, w, 6) - 0.5) * wobble
    cover = disc(x, y, 0, 0, core * (1 + warp * 1.6), 0.02)
    for _ in range(drops):
        angle, far = rng.random() * 6.283, core * 0.6 + rng.random() ** 1.6 * spread
        r = drop_size * (0.25 + rng.random() ** 2) * (1 - far)
        cx, cy = np.cos(angle) * far, np.sin(angle) * far
        cover = np.maximum(cover, disc(x, y, cx, cy, r, 0.008))
        # A thin tail back towards the middle.
        for t in np.linspace(0.7, 0.95, 5):
            cover = np.maximum(cover, disc(x, y, cx * t, cy * t, r * (t - 0.55), 0.006) * 0.8)
    edge = step(0.0, 0.07, 0.5 - np.maximum(np.abs(x), np.abs(y)))
    return cover * edge


def particle(name, h, w, cover):
    tone = fbm(h, w, 5)
    save(name, mix((60, 2, 2), (150, 12, 8), step(0.3, 0.75, tone)), cover * (0.75 + 0.25 * tone))


def cut_surface(size=256):
    x, y = grid(size, size)
    r = np.hypot(x, y) * (1 + (fbm(size, size, 6) - 0.5) * 0.35)
    angle = np.arctan2(y, x)
    muscle = fbm(size, size, 14)
    fibre = fbm(size, size, 40, 2)
    rgb = mix((66, 6, 6), (150, 26, 20), step(0.35, 0.65, muscle))
    rgb = mix(rgb, (178, 62, 50), step(0.6, 0.75, fibre) * 0.7)
    # Pale sheaths between the muscle bundles, a fat layer and skin edge further out.
    sheath = 1 - step(0.012, 0.05, np.abs(fbm(size, size, 7) - 0.5))
    rgb = mix(rgb, (196, 140, 118), sheath * 0.28)
    rgb = mix(rgb, (188, 132, 84), step(0.40, 0.44, r) * (0.5 + 0.5 * fibre))
    rgb = mix(rgb, (96, 34, 28), step(0.455, 0.49, r))
    # Spine or bone: pale ring around dark marrow, slightly off centre.
    br = np.hypot(x, y - 0.06) * (1 + 0.12 * np.sin(angle * 3 + 1))
    rgb = mix(rgb, (60, 4, 4), 1 - step(0.11, 0.14, br))
    rgb = mix(rgb, (206, 190, 156), 1 - step(0.093, 0.105, br))
    rgb = mix(rgb, (112, 28, 24), 1 - step(0.035, 0.055, br + (fibre - 0.5) * 0.05))
    # Pooled blood and wet highlights.
    rgb = mix(rgb, (48, 0, 0), step(0.55, 0.72, fbm(size, size, 5)) * 0.75)
    rgb += (step(0.72, 0.82, fbm(size, size, 24, 2)) * 42)[..., None]
    save('neck_cut', rgb)


def spray(frame, count, drops):
    size = 128
    x, y = grid(size, size)
    age = frame / (count - 1)
    head = -0.42 + 0.84 * (1 - (1 - min(age * 1.6, 1)) ** 2)
    cover = np.zeros((size, size), np.float32)
    for reach, side, radius, lag in drops:
        px = -0.42 + (head + 0.42) * reach
        py = side * (px + 0.45) + 0.22 * age * age * lag
        stretch = 2.2 - 1.2 * age
        d = np.hypot((x - px) / stretch, y - py)
        cover = np.maximum(cover, 1 - step(radius * 0.6, radius * 1.1, d))
    cover *= 1 - step(0.55, 1.0, age)
    cover *= step(0.0, 0.06, 0.5 - np.maximum(np.abs(x), np.abs(y)))
    tone = fbm(size, size, 7, 3)
    cover *= step(0.12, 0.5, tone + 0.25 * (1 - age))
    save(f'blood_spray_{frame:02d}', mix((62, 2, 2), (156, 14, 9), step(0.3, 0.7, tone)), cover)


def decal(name, size, cover):
    # The engine multiplies the surface by twice the colour, so dark red stains it.
    tone = fbm(size, size, 6)
    save(name, mix((78, 10, 8), (104, 20, 14), step(0.3, 0.7, tone)), cover * (0.8 + 0.2 * tone))


def spark():
    h, w = 64, 32
    x, y = grid(h, w)
    streak = np.exp(-(x / 0.09) ** 2) * (1 - step(0.15, 0.48, np.abs(y)))
    glow = np.exp(-(x / 0.22) ** 2 - (y / 0.28) ** 2) * 0.5
    rgb = (streak[..., None] * np.array((255, 225, 150)) + glow[..., None] * np.array((255, 110, 20)))
    save('spark', rgb)


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    cut_surface()
    particle('blood', 64, 64, splat(64, 64, 0.17, 26, 0.32, 0.09))
    particle('blood_core', 64, 64, splat(64, 64, 0.27, 8, 0.2, 0.1, 0.8))
    particle('blood_spatter', 128, 128, splat(128, 128, 0.14, 45, 0.34, 0.07, 0.8))
    x, y = grid(32, 64)
    tail = step(-0.45, 0.25, x)
    drop = np.maximum(disc(x * 1.0, y * 0.5, 0.22, 0, 0.15, 0.03),
                      (1 - step(0.5, 1.0, np.abs(y) / (0.04 + 0.24 * tail))) * tail * (x < 0.24))
    particle('blood_drop', 32, 64, drop)
    drops = [(rng.random() ** 0.6, rng.normal(0, 0.17), 0.012 + 0.045 * rng.random() ** 2, rng.random())
             for _ in range(70)]
    for frame in range(47):
        spray(frame, 47, drops)
    x, y = grid(128, 128)
    gash = 1 - step(0.5, 1.0, np.hypot(x / 0.42, (y + (fbm(128, 128, 8) - 0.5) * 0.12) / 0.07))
    decal('model_blood_slash', 128, np.maximum(gash, splat(128, 128, 0.02, 18, 0.34, 0.05)))
    decal('model_blood_small', 64, splat(64, 64, 0.13, 14, 0.3, 0.08, 0.8))
    decal('model_blood_big', 128, splat(128, 128, 0.25, 30, 0.22, 0.08, 0.9))
    decal('model_blood_tiny', 64, splat(64, 64, 0.06, 10, 0.3, 0.07))
    for n in range(1, 7):
        decal(f'world_blood_{n}', 256, splat(256, 256, 0.14 + 0.02 * (n % 4), 30 + 8 * n, 0.3, 0.07, 0.9))
    spark()


if __name__ == '__main__':
    main()
