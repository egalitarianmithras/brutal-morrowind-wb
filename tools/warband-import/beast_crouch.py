#!/usr/bin/env python3
"""Lowers the beast races' sneaking to the height of Warband's crouch.

usage: beast_crouch.py base_animkna.nif xbase_animkna.kf out.kf

Reads the player's own beast skeleton and animations and writes their sneak groups with the
hips lowered and the digitigrade legs refolded. Text keys and root travel stay as they were.
The output is made from game files: never publish it.
"""
import argparse
from pathlib import Path

import numpy as np

import convert as c

# Neck height of Warband's crouch on Morrowind's people (from the converted animations).
STILL_NECK = 65.0
WALK_NECK = 79.0
UP = np.array([0.0, 0.0, 1.0])


def unit(v):
    return v / np.linalg.norm(v)


def frame(direction, normal):
    d = unit(direction)
    n = unit(normal - d * (normal @ d))
    return np.column_stack([d, n, np.cross(d, n)])


def turn(a, b):
    """The smallest rotation taking direction a to direction b."""
    a, b = unit(a), unit(b)
    v, k = np.cross(a, b), a @ b
    m = np.array([[0, -v[2], v[1]], [v[2], 0, -v[0]], [-v[1], v[0], 0]])
    return np.eye(3) + m + m @ m / (1 + k)


class Beast:
    def __init__(self, nif, skeleton, cycles):
        self.skeleton = c.Skeleton(nif, skeleton)
        self.cycles = c.Vanilla(nif, cycles)
        self.names = [n for n in self.cycles.tracks if n in self.skeleton.node]

    def local(self, name, time):
        node = self.skeleton.node[name]
        rotation, translation = np.array(node.rotation, float), np.array(node.translation, float)
        q = self.cycles.rotation(name, time)
        if q is not None:
            rotation = c.quat_matrix(q / np.linalg.norm(q))
        data = self.cycles.tracks.get(name)
        if data is not None and data.translations.keys is not None and len(data.translations.keys):
            translation = self.cycles.translation(name, time)
        return rotation, translation

    def world(self, local):
        """Positions and rotations of the Bip01 bones, without the root's travel."""
        out = {}

        def get(name):
            if name not in out:
                rotation, translation = local[name]
                if name == 'Bip01':
                    out[name] = (np.array([0.0, 0.0, translation[2]]), rotation)
                else:
                    position, base = get(self.skeleton.parent[name])
                    out[name] = (position + base @ translation, base @ rotation)
            return out[name]

        for name in self.skeleton.bip:
            get(name)
        return out

    def pose(self, time):
        names = set(self.names) | set(self.skeleton.bip)
        names |= {self.skeleton.parent[n] for n in self.skeleton.bip if n != 'Bip01'}
        return {name: self.local(name, time) for name in names}

    def span(self, group):
        keys = self.cycles.keys
        first = 'loop start' if f'{group}: loop start' in keys else 'start'
        last = 'loop stop' if f'{group}: loop stop' in keys else 'stop'
        return keys[f'{group}: {first}'], keys[f'{group}: {last}']

    def length(self, bone):
        return np.linalg.norm(self.skeleton.node[bone].translation)

    def solve_leg(self, local, side, hip_world, hock, foot_rotation, pole):
        """Fold thigh and calf so that the hock lands on its target, knee towards `pole`."""
        thigh, calf, foot = (f'Bip01 {side} {part}' for part in ('Thigh', 'Calf', 'Foot'))
        world = self.world(local)
        hip = world[thigh][0]
        upper, lower = self.length(calf), self.length(foot)
        to = hock - hip
        reach = np.clip(np.linalg.norm(to), abs(upper - lower) + 0.5, upper + lower - 0.01)
        to = unit(to)
        bend = pole - hip
        bend = unit(bend - to * (bend @ to))
        cosine = np.clip((upper ** 2 + reach ** 2 - lower ** 2) / (2 * upper * reach), -1, 1)
        knee = hip + upper * (cosine * to + np.sqrt(1 - cosine ** 2) * bend)
        ankle = hip + to * reach
        # Turn both bones from the plane they bent in to the new one, so neither twists.
        old_thigh = world[calf][0] - world[thigh][0]
        old_calf = world[foot][0] - world[calf][0]
        old_normal = np.cross(old_thigh, old_calf)
        normal = np.cross(knee - hip, ankle - knee)
        thigh_world = frame(knee - hip, normal) @ frame(old_thigh, old_normal).T @ world[thigh][1]
        calf_world = frame(ankle - knee, normal) @ frame(old_calf, old_normal).T @ world[calf][1]
        parent = world[self.skeleton.parent[thigh]][1]
        local[thigh] = (parent.T @ thigh_world, local[thigh][1])
        local[calf] = (thigh_world.T @ calf_world, local[calf][1])
        local[foot] = (calf_world.T @ foot_rotation, local[foot][1])

    def lift_tail(self, local, floor=4.0):
        """Raise the tail at its base until none of it is under the ground."""
        tail = ['Bip01 Tail', 'Bip01 Tail1', 'Bip01 Tail2', 'Bip01 Tail3']
        if any(n not in self.skeleton.node for n in tail):
            return
        for _ in range(45):
            world = self.world(local)
            end = world[tail[-1]][0] + world[tail[-1]][1] @ np.array([16.0, 0.0, 0.0])
            points = [world[n][0] for n in tail[1:]] + [end]
            if min(p[2] for p in points) >= floor:
                return
            base = world[tail[0]][0]
            along = end - base
            side = unit(np.cross(along, UP))
            angle = np.radians(2.0)
            m = np.array([[0, -side[2], side[1]], [side[2], 0, -side[0]], [-side[1], side[0], 0]])
            rotation = np.eye(3) + np.sin(angle) * m + (1 - np.cos(angle)) * m @ m
            parent = world[self.skeleton.parent[tail[0]]][1]
            local[tail[0]] = (parent.T @ rotation @ world[tail[0]][1], local[tail[0]][1])

    def kneel(self, local, drop):
        """Standing still: left foot planted ahead, right knee down, as Warband's people do."""
        rotation, translation = local['Bip01']
        local['Bip01'] = (rotation, translation - [0, 0, drop])
        before = self.world(local)
        for side, out in (('L', -1.0), ('R', 1.0)):
            thigh, calf, foot, toe = (f'Bip01 {side} {p}' for p in ('Thigh', 'Calf', 'Foot', 'Toe0'))
            hip = before[thigh][0]
            thigh_length, calf_length = self.length(calf), self.length(foot)
            if side == 'L':
                knee = hip + thigh_length * unit(np.array([0.12 * out, 1.0, 0.06]))
                hock = knee + calf_length * unit(np.array([0.0, -0.85, -0.53]))
                hock[2] = max(hock[2], 13.0)
                toes = np.array([0.0, 0.75, -0.66])
            else:
                down = np.clip((hip[2] - 4.0) / thigh_length, 0.0, 0.95)
                knee = hip + thigh_length * np.array([0.12 * out, np.sqrt(1 - down ** 2 - 0.0144), -down])
                hock = knee + calf_length * unit(np.array([0.0, -0.95, 0.31]))
                toes = np.array([0.0, 0.70, -0.71])
            toe_offset = before[foot][1] @ self.skeleton.node[toe].translation
            foot_rotation = turn(toe_offset, toes) @ before[foot][1]
            self.solve_leg(local, side, hip, hock, foot_rotation, knee)
            # The claws stay as flat on the ground as they stood.
            local[toe] = (foot_rotation.T @ before[toe][1], local[toe][1])

    def stalk(self, local, drop):
        """Walking: the hips go down and the knees fold further; the feet do as they did."""
        before = self.world(local)
        rotation, translation = local['Bip01']
        local['Bip01'] = (rotation, translation - [0, 0, drop])
        for side in 'LR':
            thigh, calf, foot = (f'Bip01 {side} {p}' for p in ('Thigh', 'Calf', 'Foot'))
            # A knee stays ahead of its hip as the hip comes down.
            pole = before[calf][0] - [0, 0, drop * 0.5]
            self.solve_leg(local, side, before[thigh][0], before[foot][0], before[foot][1], pole)

    def crouched(self, group):
        """The group's frame times and the lowered pose at each."""
        begin, end = self.span(group)
        start = self.cycles.keys[f'{group}: start']
        stop = self.cycles.keys[f'{group}: stop']
        times = np.linspace(start, stop, max(int(np.ceil((stop - start) * 30)), 2) + 1)
        times = np.unique(np.concatenate([times, [begin, end]]))
        neck = np.mean([self.world(self.pose(t))['Bip01 Neck'][0][2] for t in np.linspace(begin, end, 24)])
        still = group.startswith('idle')
        drop = max(neck - (STILL_NECK if still else WALK_NECK), 0.0)
        poses = []
        for time in times:
            local = self.pose(time)
            (self.kneel if still else self.stalk)(local, drop)
            self.lift_tail(local)
            poses.append(local)
        return times, poses, drop


def sneak_groups(beast):
    groups = {k.split(':')[0] for k in beast.cycles.keys}
    return sorted(g for g in groups if g.startswith(('sneak', 'idlesneak')) and f'{g}: start' in beast.cycles.keys)


def build(nif, skeleton, cycles, out):
    beast = Beast(nif, skeleton, cycles)
    groups = sneak_groups(beast)
    frames, keys = {}, []
    for group in groups:
        times, poses, drop = beast.crouched(group)
        frames.update({float(t): p for t, p in zip(times, poses)})
        print(f'{group}: lowered {drop:.1f}')
    # The original keys, footsteps included, wherever they fall inside a sneak group.
    spans = [(beast.cycles.keys[f'{g}: start'], beast.cycles.keys[f'{g}: stop']) for g in groups]
    source = nif.NiStream()
    source.load(cycles)
    for time, text in source.root.extra_data.keys:
        if any(first - 1e-3 <= time <= last + 1e-3 for first, last in spans):
            lines = [line for line in text.split('\r\n') if line
                     and (line.split(':')[0].lower() in groups or line.lower().startswith('sound'))]
            if lines:
                keys.append((float(time), '\r\n'.join(lines)))
    times = np.array(sorted(frames), np.float32)[:, None]
    stream = nif.NiStream()
    extra = nif.NiTextKeyExtraData(keys=np.array(sorted(keys, key=lambda k: k[0]), dtype='<f,O'))
    stream.root = nif.NiSequenceStreamHelper(extra_data=extra)
    for name in beast.names:
        rotations, positions, previous = [], [], None
        for time in sorted(frames):
            rotation, translation = frames[time][name]
            if name == 'Bip01':
                # Keep the root's travel, which sets the walking speed.
                original = beast.cycles.translation(name, time)
                translation = np.array([original[0], original[1], translation[2]])
            q = c.matrix_quat(rotation)
            if previous is not None and previous @ q < 0:
                q = -q
            previous = q
            rotations.append(q)
            positions.append(translation)
        data = nif.NiKeyframeData(
            rotations=nif.NiRotData(keys=np.hstack([times, np.array(rotations, np.float32)])),
            translations=nif.NiPosData(keys=np.hstack([times, np.array(positions, np.float32)])))
        stream.root.extra_datas.append(nif.NiStringExtraData(string_data=name))
        stream.root.controllers.append(nif.NiKeyframeController(
            data=data, start_time=0.0, stop_time=float(times[-1, 0]), flags=12))
    out.parent.mkdir(parents=True, exist_ok=True)
    stream.save(out)
    return beast


if __name__ == '__main__':
    from es3 import nif
    parser = argparse.ArgumentParser()
    parser.add_argument('skeleton')
    parser.add_argument('cycles')
    parser.add_argument('out', type=Path)
    args = parser.parse_args()
    build(nif, args.skeleton, args.cycles, args.out)
