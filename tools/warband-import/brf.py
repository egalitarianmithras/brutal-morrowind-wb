"""Read skeletons and skeleton animations from Warband .brf resources.

The layout and axis conventions follow OpenBRF by Marco Tarini (GPL).
"""
import struct
from pathlib import Path

import numpy as np


class Reader:
    def __init__(self, data):
        self.data, self.pos = data, 0

    def take(self, fmt):
        values = struct.unpack_from('<' + fmt, self.data, self.pos)
        self.pos += struct.calcsize('<' + fmt)
        return values if len(values) > 1 else values[0]

    def string(self):
        size = self.take('I')
        if size > 255:
            raise ValueError(f'bad string length {size} at {self.pos - 4}')
        value = self.data[self.pos:self.pos + size].decode('latin-1')
        self.pos += size
        return value

    def point(self):
        x, z, y = self.take('3f')
        return np.array([x, y, z])



def read_skeleton(r):
    name = r.string()
    bones = []
    for _ in range(r.take('I')):
        parent = r.take('i')
        size = struct.unpack_from('<I', r.data, r.pos)[0]
        label = f'bone{len(bones)}'
        if 0 < size < 99:
            label = r.string()
            r.take('i')
        x, z, y, t = (r.point() for _ in range(4))
        bones.append({'name': label, 'parent': parent, 'x': x, 'y': y, 'z': z, 't': t})
    return name, bones


def quat_mul(a, b):
    aw, ax, ay, az = a
    bw, bx, by, bz = b
    return np.array([aw * bw - ax * bx - ay * by - az * bz,
                     aw * bx + ax * bw + ay * bz - az * by,
                     aw * by - ax * bz + ay * bw + az * bx,
                     aw * bz + ax * by - ay * bx + az * bw])


def read_animation(r):
    """Return name and per-bone {frame: quaternion wxyz} tracks plus root translation keys."""
    name = r.string()
    tracks = []
    for bone in range(r.take('I')):
        keys = {}
        for _ in range(r.take('I')):
            frame = r.take('i')
            f0, f1, f2, f3 = r.take('4f')
            p = (f3, f0, f2, f1)                       # disk order
            q = np.array([p[0], p[3], -p[2], p[1]])    # OpenBRF axis change
            if bone == 0:
                half = 0.5 ** 0.5
                q = quat_mul(q, np.array([0.0, half, 0.0, half]))
            keys[frame] = q / np.linalg.norm(q)
        tracks.append(keys)
    translation = {}
    for _ in range(r.take('I')):
        frame = r.take('i')
        point = r.point()
        # Same change of axes as the skeleton's bone offsets.
        translation[frame] = point
    return name, tracks, translation


ANIMATIONS = struct.pack('<I', 13) + b'skeleton_anim'


def load(path):
    """All skeletons and animations of one file.

    Sections of other kinds cannot be measured without reading them, so one is skipped by
    jumping to the animation section after it. A file with none is refused.
    """
    r = Reader(Path(path).read_bytes())
    skeletons, animations = {}, {}
    while True:
        token = r.string()
        if token == 'end':
            return skeletons, animations
        if token == 'rfver ':
            r.take('i')
        elif token == 'skeleton':
            for _ in range(r.take('I')):
                name, bones = read_skeleton(r)
                skeletons[name] = bones
        elif token == 'skeleton_anim':
            for _ in range(r.take('I')):
                name, tracks, translation = read_animation(r)
                animations[name] = (tracks, translation)
        else:
            found = r.data.find(ANIMATIONS, r.pos)
            if found < 0:
                if animations:
                    return skeletons, animations
                raise ValueError(f'{path}: unsupported section {token!r}')
            r.pos = found
