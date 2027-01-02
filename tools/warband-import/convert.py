#!/usr/bin/env python3
"""Fit Warband animations from your own install onto your own Morrowind skeleton.

    convert.py <warband folder> <folder with xbase_anim*.nif/.kf> <output folder> --es3 <io_scene_mw/lib>

Writes a data folder with Animations/xbase_anim(.1st)/warband.kf. The output is
made from game files: keep it private.
"""
import argparse
from pathlib import Path
import re
import sys

import numpy as np

import brf

FPS = 30
# Warband is Y up, faces +Z and is left-handed; Morrowind is Z up, faces +Y and is right-handed.
# The change is therefore a reflection, which also keeps each side's limbs on that side.
AXES = np.array([[1.0, 0, 0], [0, 0, 1], [0, 1, 0]])

# Morrowind bone: Warband bone, and the (Morrowind child, Warband child) that give its rest direction.
BONES = {
    'Bip01 Pelvis': ('abdomen', None), 'Bip01 Spine': ('abdomen', None), 'Bip01 Spine1': ('spine', None),
    'Bip01 Spine2': ('thorax', None), 'Bip01 Neck': ('thorax', None), 'Bip01 Head': ('head', None),
}
for side, s in (('L', 'L'), ('R', 'R')):
    BONES.update({
        f'Bip01 {side} Clavicle': (f'shoulder.{s}', (f'Bip01 {side} UpperArm', f'upperarm.{s}')),
        f'Bip01 {side} UpperArm': (f'upperarm.{s}', (f'Bip01 {side} Forearm', f'forearm.{s}')),
        f'Bip01 {side} Forearm': (f'forearm.{s}', (f'Bip01 {side} Hand', f'hand.{s}')),
        f'Bip01 {side} Hand': (f'hand.{s}', (f'Bip01 {side} Hand', f'hand.{s}', 'parent')),
        f'Bip01 {side} Thigh': (f'thigh.{s}', (f'Bip01 {side} Calf', f'calf.{s}')),
        f'Bip01 {side} Calf': (f'calf.{s}', (f'Bip01 {side} Foot', f'foot.{s}')),
        f'Bip01 {side} Foot': (f'foot.{s}', None),
    })


def quat_matrix(q):
    w, x, y, z = q / np.linalg.norm(q)
    return np.array([[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
                     [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
                     [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]])


def matrix_quat(m):
    k = np.array([[m[0, 0] - m[1, 1] - m[2, 2], m[1, 0] + m[0, 1], m[2, 0] + m[0, 2], m[2, 1] - m[1, 2]],
                  [m[1, 0] + m[0, 1], m[1, 1] - m[0, 0] - m[2, 2], m[2, 1] + m[1, 2], m[0, 2] - m[2, 0]],
                  [m[2, 0] + m[0, 2], m[2, 1] + m[1, 2], m[2, 2] - m[0, 0] - m[1, 1], m[1, 0] - m[0, 1]],
                  [m[2, 1] - m[1, 2], m[0, 2] - m[2, 0], m[1, 0] - m[0, 1], np.trace(m)]]) / 3
    q = np.linalg.eigh(k)[1][:, -1][[3, 0, 1, 2]]
    return q if q[0] >= 0 else -q


def between(a, b):
    """Shortest rotation taking direction a to direction b."""
    a, b = a / np.linalg.norm(a), b / np.linalg.norm(b)
    v, c = np.cross(a, b), float(a @ b)
    if c < -0.9999:
        return -np.eye(3)
    k = np.array([[0, -v[2], v[1]], [v[2], 0, -v[0]], [-v[1], v[0], 0]])
    return np.eye(3) + k + k @ k / (1 + c)


class Warband:
    def __init__(self, folder, module=None):
        folder = Path(folder)
        self.animations, skeletons = {}, {}
        resources = sorted((folder / 'CommonRes').glob('*.brf'))
        if module:
            resources += sorted((module / 'Resource').glob('*.brf'))
        for path in resources:
            try:
                s, a = brf.load(path)
            except ValueError:
                continue  # meshes, materials and other resources
            skeletons.update(s)
            self.animations.update(a)
        self.bones = skeletons['skel_human']
        self.index = {b['name']: i for i, b in enumerate(self.bones)}
        self.actions = read_actions(folder / 'Modules/Native/actions.txt')
        if module:
            # An action whose animation cannot be read stays as Native has it.
            for name, action in read_actions(module / 'actions.txt').items():
                if action[1] in self.animations:
                    self.actions[name] = action
                elif name in self.actions and self.actions[name] != action:
                    print(f'  {name}: {action[1]} not found, using Native')
        # Held and reversed poses that Native has no action of its own for.
        # The take-off is half as fast again as Warband's; the fall itself is untouched.
        duration, *rest_of_jump = self.actions['jump']
        self.actions['jump'] = (duration / 1.5, *rest_of_jump)
        # The one of Warband's one-handed stances with the blade resting at the side.
        if 'sword_loop03' in self.animations:
            self.actions['stand_resting'] = (10.0, 'sword_loop03', 0, 100)
        self.actions['stand_shoulder'] = self.actions['stand_greatsword']
        self.actions['crouch_pose'] = (2.0, 'crouch_down', 50, 50)
        duration = self.actions['walk_forward_crouch'][0]
        self.actions['walk_backward_crouch'] = (duration, 'low_walk', 48, 0)
        # Bone offsets use OpenBRF's axis change, except the root's.
        self.offsets = [b['t'] if b['parent'] < 0 else np.array([b['t'][2], -b['t'][1], b['t'][0]])
                        for b in self.bones]
        # Rest axes, with OpenBRF's change of coordinates (none but a relabelling for the root).
        swap = np.array([[0.0, 0, 1], [0, -1, 0], [1, 0, 0]])
        rest = []
        for b in self.bones:
            m = np.eye(3) if b['parent'] < 0 else swap
            rest.append(np.stack([m @ b['z'], -(m @ b['y']), m @ b['x']], axis=1))
        self.rest_rotation, self.rest_position = self.chain(rest, self.offsets[0])

    def has(self, action):
        return action in self.actions and self.actions[action][1] in self.animations

    def chain(self, local, root_position):
        rotation, position = [], []
        for i, b in enumerate(self.bones):
            p = b['parent']
            if p < 0:
                rotation.append(local[i])
                position.append(root_position)
            else:
                rotation.append(rotation[p] @ local[i])
                position.append(position[p] + rotation[p] @ self.offsets[i])
        return rotation, position

    def weapon_frame(self, delta):
        """Morrowind's Weapon Bone orientation (edge, blade, flat) for a Warband pose.

        Warband turns its weapon bone on its own: the blade lies along item.R's X axis and
        the cutting edge along its Z axis.
        """
        item = self.index['item.R']
        axes = delta[item] @ AXES @ self.rest_rotation[item]
        edge, blade = axes[:, 2], axes[:, 0]
        return np.stack([edge, blade, np.cross(edge, blade)], axis=1)

    def positions(self, resource, frame):
        """Joint positions of a frame in Morrowind axes."""
        self.pose(resource, frame)
        return self.last_positions

    def pose(self, resource, frame):
        """World rotations relative to the rest pose, and the root's offset, in Morrowind axes."""
        tracks, translation = self.animations[resource]

        def sample(keys):
            times = sorted(keys)
            hi = int(np.searchsorted(times, frame))
            if hi == 0:
                return keys[times[0]], keys[times[0]], 0.0
            if hi == len(times):
                return keys[times[-1]], keys[times[-1]], 0.0
            a, b = times[hi - 1], times[hi]
            return keys[a], keys[b], (frame - a) / (b - a)

        local = []
        for keys in tracks:
            a, b, f = sample(keys)
            if a @ b < 0:
                b = -b
            local.append(quat_matrix(a * (1 - f) + b * f).T)
        a, b, f = sample(translation)
        root = a * (1 - f) + b * f
        rotation, position = self.chain(local, root + self.offsets[0])
        self.last_positions = [AXES @ p for p in position]
        # The change from the skin's rest pose, as OpenBRF applies it to meshes.
        return [AXES @ r @ rest.T @ AXES.T for r, rest in zip(rotation, self.rest_rotation)], AXES @ root


def read_actions(path):
    lines = path.read_text(encoding='latin-1').split('\n')
    actions = {}
    for i, line in enumerate(lines):
        head = line.split()
        if len(head) == 4 and re.match(r'[a-z]\w+$', head[0]) and head[3].isdigit() and int(head[3]) > 0:
            duration, resource, begin, end = lines[i + 1].split()[:4]
            actions[head[0]] = (float(duration), resource, int(begin), int(end))
    return actions


class Skeleton:
    def __init__(self, nif, path):
        stream = nif.NiStream()
        stream.load(path)
        nodes = list(stream.objects_of_type(nif.NiNode))
        self.parent = {c.name: n.name for n in nodes for c in n.children if isinstance(c, nif.NiNode)}
        self.node = {n.name: n for n in nodes}
        self.rotation, self.position = {}, {}
        for node in nodes:
            self.world(node.name)
        self.bip = [n.name for n in nodes if n.name == 'Bip01' or n.name.startswith('Bip01 ')]

    def world(self, name):
        if name not in self.rotation:
            node, parent = self.node[name], self.parent.get(name)
            if parent is None:
                self.rotation[name], self.position[name] = node.rotation.copy(), node.translation.copy()
            else:
                self.world(parent)
                self.rotation[name] = self.rotation[parent] @ node.rotation
                self.position[name] = self.position[parent] + self.rotation[parent] @ node.translation
        return self.rotation[name]


def alignments(warband, skeleton):
    """Per bone, the rotation from Morrowind's rest direction to Warband's."""
    out = {}
    for name, (source, child) in BONES.items():
        if child is None:
            out[name] = np.eye(3)
        elif len(child) == 3:
            out[name] = out[skeleton.parent[name]]
        else:
            target = skeleton.position[child[0]] - skeleton.position[name]
            direction = AXES @ (warband.rest_position[warband.index[child[1]]]
                                - warband.rest_position[warband.index[source]])
            out[name] = between(target, direction)
    return out


class Vanilla:
    """Morrowind's own cycles, for the few poses that stay as they were."""

    def __init__(self, nif, path):
        stream = nif.NiStream()
        stream.load(path)
        root = stream.root
        self.keys = {}
        for time, text in root.extra_data.keys:
            for line in text.split('\r\n'):
                if line:
                    self.keys[line.strip().lower()] = float(time)
        names = [e.string_data for e in root.extra_datas if isinstance(e, nif.NiStringExtraData)]
        self.tracks = {name: c.data for name, c in zip(names, root.controllers)}

    def span(self, group, first='start', last='stop'):
        return self.keys[f'{group}: {first}'], self.keys[f'{group}: {last}']

    def rotation(self, name, time):
        """Local rotation quaternion of a bone, or None if the cycle leaves it alone."""
        data = self.tracks.get(name)
        keys = None if data is None else data.rotations.keys
        if keys is None or len(keys) == 0:
            return None
        hi = int(np.searchsorted(keys[:, 0], time))
        a = keys[max(hi - 1, 0)]
        b = keys[min(hi, len(keys) - 1)]
        f = 0.0 if b[0] == a[0] else float(np.clip((time - a[0]) / (b[0] - a[0]), 0, 1))
        qa, qb = a[1:5], b[1:5]
        return qa * (1 - f) + (qb if qa @ qb >= 0 else -qb) * f

    def translation(self, name, time):
        keys = self.tracks[name].translations.keys
        return np.array([np.interp(time, keys[:, 0], keys[:, i]) for i in (1, 2, 3)])


def is_arm(name):
    return name.startswith(('Bip01 L ', 'Bip01 R ')) and not any(
        part in name for part in ('Thigh', 'Calf', 'Foot', 'Toe'))


class Timeline:
    def __init__(self, warband, skeleton, vanilla, arm_offset=(0, 0, 0)):
        self.vanilla = vanilla
        self.back = None  # motions to draw from the back with, if not Morrowind's own
        self.warband, self.skeleton = warband, skeleton
        self.arm_offset = np.array(arm_offset, float)  # actor space: right, forward, up
        self.shoulders = {name: [] for name in ('Bip01 L Clavicle', 'Bip01 R Clavicle')}
        self.align = alignments(warband, skeleton)
        self.animated = skeleton.bip + ['Weapon Bone']
        self.times, self.rotations, self.root, self.keys = [], {n: [] for n in self.animated}, [], []
        self.held = []  # the Weapon Bone's place in the right hand, per pose
        # First person: the hands stay where arm_offset puts them, but the shoulders stay here.
        self.shoulders_at = None
        self.clock = 0.0
        hip = skeleton.position['Bip01'][2]
        self.scale = hip / warband.offsets[0][1]

    def frames(self, action):
        duration, resource, begin, end = self.warband.actions[action]
        count = max(2, int(round(duration * FPS)) + 1)
        return [(duration * i / (count - 1), resource, begin + (end - begin) * i / (count - 1))
                for i in range(count)]

    def reach(self, action, side='R'):
        """Fraction of an action at which a hand is furthest ahead of the head."""
        hand, head = self.warband.index[f'hand.{side}'], self.warband.index['head']
        ahead = []
        for _, resource, frame in self.frames(action):
            tracks_root = self.warband.positions(resource, frame)
            ahead.append(tracks_root[hand][1] - tracks_root[head][1])
        return int(np.argmax(ahead)) / (len(ahead) - 1)

    def foot(self, side, sample):
        """Ankle position of a stored pose, relative to the hips' ground point."""
        sk = self.skeleton
        chain = [f'Bip01 {side} Foot']
        while chain[-1] != 'Bip01':
            chain.append(sk.parent[chain[-1]])
        rotation = sk.rotation.get(sk.parent.get('Bip01'), np.eye(3))
        point = np.array([0.0, 0.0, self.root[sample][2]])
        for name in reversed(chain):
            if name != 'Bip01':
                point = point + rotation @ sk.node[name].translation
            rotation = rotation @ quat_matrix(np.array(self.rotations[name][sample]))
        return point

    def footfalls(self, first):
        """When each foot comes down in the cycle stored from `first`, in seconds from its start."""
        count = len(self.times) - first - 1  # the last pose repeats the first
        out = {}
        for side in 'LR':
            height = np.array([self.foot(side, first + i)[2] for i in range(count)])
            down = height - height.min() < 2.5
            lands = [i for i in range(count) if down[i] and not down[i - 1]]
            if not lands:  # a foot that never clearly lifts: its lowest point
                lands = [int(np.argmin(height))]
            # Of several touches, the one the foot then rests on longest is the step.
            def rest(i):
                length = 0
                while length < count and down[(i + length) % count]:
                    length += 1
                return length
            out[side] = self.times[first + max(lands, key=rest)] - self.times[first]
        return out

    def lengthen(self, first, factor):
        """Make the steps from `first` on longer: each foot swings `factor` times as far to the
        front and back, the knee bending to suit and the hips dipping where the leg is too short."""
        poses, ankles = [], {'L': [], 'R': []}
        for i in range(first, len(self.times)):
            world = {}
            for name in self.animated:
                parent = self.skeleton.parent.get(name)
                base = world.get(parent, self.skeleton.rotation.get(parent, np.eye(3)))
                world[name] = base @ quat_matrix(np.array(self.rotations[name][i]))
            place = self.placer(world)
            legs = {}
            for side in 'LR':
                hip, knee, ankle = (place(f'Bip01 {side} {part}') for part in ('Thigh', 'Calf', 'Foot'))
                legs[side] = (hip, knee, ankle)
                ankles[side].append(ankle[1])
            poses.append((world, legs))
        middle = {side: (min(ys) + max(ys)) / 2 for side, ys in ankles.items()}
        targets, dips = [], []
        for world, legs in poses:
            dip, wanted = 0.0, {}
            for side, (hip, knee, ankle) in legs.items():
                target = ankle.copy()
                target[1] = middle[side] + factor * (ankle[1] - middle[side])
                wanted[side] = target
                reach = 0.995 * (np.linalg.norm(knee - hip) + np.linalg.norm(ankle - knee))
                line = target - hip
                flat = min(float(np.hypot(line[0], line[1])), reach)
                dip = max(dip, -line[2] - float(np.sqrt(reach ** 2 - flat ** 2)))
            targets.append(wanted)
            dips.append(dip)
        # Ease the hips down and up again round the cycle, never less than a leg needs.
        count = len(dips)
        widest = np.array([max(dips[(i + j) % (count - 1)] for j in range(-3, 4)) for i in range(count)])
        eased = np.array([np.mean([widest[(i + j) % (count - 1)] for j in range(-3, 4)]) for i in range(count)])
        for index, ((world, legs), wanted, dip) in enumerate(zip(poses, targets, eased)):
            sample = first + index
            self.root[sample] = self.root[sample] - [0.0, 0.0, dip]
            place = self.placer(world)
            for side in 'LR':
                upper, lower, foot = (f'Bip01 {side} {part}' for part in ('Thigh', 'Calf', 'Foot'))
                self.reach_limb(world, place, upper, lower, foot, wanted[side] + [0.0, 0.0, dip])
            for name in self.animated:
                parent = self.skeleton.parent.get(name)
                base = world.get(parent, self.skeleton.rotation.get(parent, np.eye(3)))
                q = matrix_quat(base.T @ world[name])
                if q @ self.rotations[name][sample] < 0:
                    q = -q
                self.rotations[name][sample] = q

    def stance_speed(self, first, direction):
        """How fast the planted foot travels backwards in the poses from `first` on."""
        axis = 0 if direction[0] else 1
        times = np.array(self.times[first:])
        speeds = []
        for side in ('L', 'R'):
            feet = np.array([self.foot(side, i) for i in range(first, len(self.times))])
            feet[:, axis] += np.array([r[axis] for r in self.root[first:]])
            planted = (feet[:, 2] - feet[:, 2].min()) < 2.5
            velocity = -direction[axis] * np.diff(feet[:, axis]) / np.diff(times)
            speeds += list(velocity[planted[:-1] & planted[1:] & (velocity > 0)])
        return float(np.median(speeds))

    def with_arms(self, delta, stance):
        """A pose with the arms of another, carried by its own chest."""
        chest = self.warband.index['thorax']
        turn = delta[chest] @ stance[chest].T
        arms = ('shoulder', 'upperarm', 'forearm', 'hand', 'item')
        return [turn @ stance[i] if b['name'].split('.')[0] in arms else delta[i]
                for i, b in enumerate(self.warband.bones)]

    def grip(self, resource, frame):
        """Where Warband's left hand holds the handle: distance along it from the right hand
        towards the blade, and how firmly it counts as holding on (0 to 1)."""
        delta, _ = self.warband.pose(resource, frame)
        position = self.warband.last_positions
        blade = self.warband.weapon_frame(delta)[:, 1]
        reach = position[self.warband.index['hand.L']] - position[self.warband.index['hand.R']]
        along = float(reach @ blade)
        aside = float(np.linalg.norm(reach - along * blade))
        return along * self.scale, float(np.clip((0.32 - aside) / 0.1, 0.0, 1.0))

    def place_left_hand(self, world, along, weight):
        """Bend the left arm until its palm is on the Morrowind weapon's handle.

        The two games' arms differ in proportion, so copied joint angles leave a gap.
        """
        place = self.placer(world)

        hand = 'Bip01 L Hand'
        wrist = place(hand)
        # The left palm sits where the Weapon Bone does in the right hand, mirrored.
        target = place('Weapon Bone') + world['Weapon Bone'][:, 1] * along - world[hand] @ self.palm()
        self.reach_arm(world, place, 'L', wrist + weight * (target - wrist))

    def palm(self):
        """Where the left hand holds something, in the hand's own axes."""
        sk = self.skeleton
        in_right = sk.position['Weapon Bone'] - sk.position['Bip01 R Hand']
        return sk.rotation['Bip01 L Hand'].T @ (in_right * np.array([-1.0, 1.0, 1.0]))

    def placer(self, world):
        """Joint positions of a pose, measured from the Bip01 root."""
        sk, position = self.skeleton, {}

        def place(name):
            if name not in position:
                parent = sk.parent.get(name)
                if name == 'Bip01' or parent is None:
                    position[name] = np.zeros(3)
                else:
                    offset = sk.node[name].translation
                    if name in self.shoulders:
                        offset = offset + world[parent].T @ self.arm_offset
                    position[name] = place(parent) + world[parent] @ offset
            return position[name]

        return place

    def reach_arm(self, world, place, side, target):
        """Bend an arm until its wrist is at `target`; the hand keeps its own facing."""
        self.reach_limb(world, place, *(f'Bip01 {side} {part}' for part in ('UpperArm', 'Forearm', 'Hand')), target)

    def reach_limb(self, world, place, upper, fore, hand, target, toward=None):
        """Two-bone reach, keeping the middle joint bent the way it was, or `toward` a direction."""
        shoulder, elbow, wrist = place(upper), place(fore), place(hand)
        first, second = np.linalg.norm(elbow - shoulder), np.linalg.norm(wrist - elbow)
        line = target - shoulder
        distance = np.clip(np.linalg.norm(line), abs(first - second) + 0.1, first + second - 0.1)
        line = line / np.linalg.norm(line)
        bend = elbow - shoulder if toward is None else np.array(toward, float)
        bend = bend - (bend @ line) * line
        if np.linalg.norm(bend) < 1e-3:
            bend = np.cross(line, [1.0, 0.0, 0.0])
        bend = bend / np.linalg.norm(bend)
        cosine = np.clip((first ** 2 + distance ** 2 - second ** 2) / (2 * first * distance), -1.0, 1.0)
        new_elbow = shoulder + first * (cosine * line + np.sqrt(1 - cosine ** 2) * bend)
        swing = between(elbow - shoulder, new_elbow - shoulder)
        world[upper] = swing @ world[upper]
        flex = between(swing @ (wrist - elbow), shoulder + distance * line - new_elbow)
        world[fore] = flex @ swing @ world[fore]

    def shoulders_back(self, world):
        """Move the shoulders back to the sides of the chest, the arms reaching as far as before.

        The camera then sees hands, forearms and weapon, not the upper arms. Returns the
        shoulders' new offset.
        """
        place = self.placer(world)
        targets = {side: place(f'Bip01 {side} Hand') for side in ('L', 'R')}
        forward, self.arm_offset = self.arm_offset, self.shoulders_at
        try:
            place = self.placer(world)
            for side, target in targets.items():
                # Elbows out and down, so that a raised arm passes beside the view.
                self.reach_limb(world, place, *(f'Bip01 {side} {part}' for part in ('UpperArm', 'Forearm', 'Hand')),
                                target, toward=(1.0 if side == 'R' else -1.0, -0.2, -0.7))
        finally:
            self.arm_offset = forward
        return self.shoulders_at

    def posed(self, group):
        """World rotations of every bone in the first pose of a Morrowind cycle."""
        time, world = self.vanilla.span(group)[0], {}
        for name in self.animated:
            parent = self.skeleton.parent.get(name)
            base = world.get(parent, self.skeleton.rotation.get(parent, np.eye(3)))
            own = self.vanilla.rotation(name, time)
            world[name] = base @ (self.skeleton.node[name].rotation if own is None
                                  else quat_matrix(own / np.linalg.norm(own)))
        return world

    def add(self, actions, direction=None, level=False, arms=None, hold=None, pace=None, stride=1.0,
            right_wrist=False):
        """Append the named actions back to back; return (start, [duration of each]).

        `arms` names an action whose first pose the arms keep throughout; `hold` names a
        Morrowind cycle whose first arm pose is held still instead. `pace` is the (length, speed)
        a cycle must have, to step like another. `right_wrist` keeps Morrowind's right wrist.
        """
        start, offset, lengths, centre = self.clock, 0.0, [], None
        hold = self.posed(hold) if hold else None
        samples, holders = [], []  # holders: the action that drives each sample's arms
        for action in actions:
            frames = self.frames(action)
            samples += [(offset + t, r, f) for t, r, f in (frames if not samples else frames[1:])]
            holders += [arms or action] * (len(samples) - len(holders))
            offset += frames[-1][0]
            lengths.append(frames[-1][0])
        if pace:
            samples = [(t * pace[0] / offset, r, f) for t, r, f in samples]
            offset, lengths = pace[0], [pace[0]]
        poses = [self.warband.pose(r, f) for _, r, f in samples]
        if arms:
            _, resource, frame = self.frames(arms)[0]
            stance, _ = self.warband.pose(resource, frame)
            poses = [(self.with_arms(delta, stance), root) for delta, root in poses]
        if level:  # the engine itself moves a jumping actor up and down
            for _, root in poses:
                root[2] = poses[0][1][2]
        first = len(self.times)
        centre = np.mean([p[1] for p in poses], axis=0) if direction else poses[0][1].copy()
        centre[2] = 0
        rest = self.skeleton.position['Bip01']
        grips = []
        for (_, resource, frame), holder in zip(samples, holders):
            if arms:
                _, resource, frame = self.frames(arms)[0]
            two_handed = any(word in holder for word in TWO_HANDED)
            grips.append(self.grip(resource, frame) if two_handed else None)
        for (t, _, _), (delta, root), grip, holder in zip(samples, poses, grips, holders):
            shield_wrist = not any(word in holder for word in TWO_HANDED + ('fist', 'defend') + THROWS)
            # The hips always face ahead. The engine takes them from the walking animation and
            # the chest from the attack, so a turn kept in the hips would swing the aim aside.
            forward = delta[self.warband.index['abdomen']] @ np.array([0.0, 1.0, 0.0])
            yaw = np.arctan2(-forward[0], forward[1])
            unturn = np.array([[np.cos(yaw), np.sin(yaw), 0], [-np.sin(yaw), np.cos(yaw), 0], [0, 0, 1]])
            world = {}
            # The arm chain is finished before the hands' own children are placed on it.
            for name in self.animated:
                parent = self.skeleton.parent.get(name)
                base = world.get(parent, self.skeleton.rotation.get(parent, np.eye(3)))
                if name == 'Weapon Bone':
                    world[name] = self.warband.weapon_frame(delta)
                elif name in BONES:
                    source = self.warband.index[BONES[name][0]]
                    world[name] = delta[source] @ self.align[name] @ self.skeleton.rotation[name]
                    if name in ('Bip01', 'Bip01 Pelvis', 'Bip01 Spine'):
                        world[name] = unturn @ world[name]
                else:
                    world[name] = base @ self.skeleton.node[name].rotation
            if holder.startswith('stand_shoulder'):
                # Carry the blade out from the neck, over the right shoulder.
                place = self.placer(world)
                self.reach_arm(world, place, 'R', place('Bip01 R Hand') + SHOULDER_SHIFT)
            if holder in THROWS:
                # Warband's javelins are modelled the other way round from a spear: turn the tip ahead.
                world['Weapon Bone'] = world['Weapon Bone'] * np.array([1.0, -1.0, -1.0])
            if grip and grip[1] > 0:
                self.place_left_hand(world, *grip)
            if right_wrist:
                # Warband cocks the empty right hand forward; keep Morrowind's own wrist.
                own = self.vanilla.rotation('Bip01 R Hand', self.vanilla.span('idle')[0])
                if own is not None:
                    world['Bip01 R Hand'] = world['Bip01 R Forearm'] @ quat_matrix(own / np.linalg.norm(own))
            reached = self.arm_offset
            if self.shoulders_at is not None:
                reached = self.shoulders_back(world)
            self.held.append(self.skeleton.node['Weapon Bone'].translation)
            for name in self.animated:
                parent = self.skeleton.parent.get(name)
                base = world.get(parent, self.skeleton.rotation.get(parent, np.eye(3)))
                if name != 'Weapon Bone' and name not in BONES:
                    world[name] = base @ self.skeleton.node[name].rotation
                if hold and is_arm(name):
                    world[name] = hold[name]
                elif name == 'Bip01 L Hand' and shield_wrist:
                    own = self.vanilla.rotation(name, self.vanilla.span('idle1h')[0])
                    if own is not None:
                        world[name] = base @ quat_matrix(own / np.linalg.norm(own))
                q = matrix_quat(base.T @ world[name])
                track = self.rotations[name]
                if track and track[-1] @ q < 0:
                    q = -q
                track.append(q)
                if name in self.shoulders:
                    self.shoulders[name].append(self.skeleton.node[name].translation + base.T @ reached)
            self.times.append(start + t)
            self.root.append(rest + self.scale * (root - centre))
        if stride != 1.0:
            self.lengthen(first, stride)
        if direction:
            speed = pace[1] if pace else self.stance_speed(first, direction)
            self.last_pace = (offset, speed)
            print(f'  {actions[0]}: {speed:.0f} units/s')
            for i in range(first, len(self.times)):
                self.root[i] = self.root[i] + np.array(direction) * speed * (self.times[i] - start)
        self.clock = start + offset + 0.2
        return start, lengths

    def copy(self, source, group, first, last, reverse=None, motions=None):
        """Carry one of Morrowind's own motions over to another group.

        With `reverse` it is played backwards, and `reverse` renames its keys. `motions` is
        another set of Morrowind animations to copy from.
        """
        motions = motions or self.vanilla
        begin, end = motions.span(source, first, last)
        count = max(2, int(round((end - begin) * FPS)) + 1)
        start = self.clock
        for index, time in enumerate(np.linspace(begin, end, count)):
            if reverse:
                time = begin + end - time
            world = {}
            for name in self.animated:
                parent = self.skeleton.parent.get(name)
                base = world.get(parent, self.skeleton.rotation.get(parent, np.eye(3)))
                own = motions.rotation(name, time)
                if own is None:
                    own = matrix_quat(self.skeleton.node[name].rotation)
                own = own / np.linalg.norm(own)
                world[name] = base @ quat_matrix(own)
            for name in self.animated:
                parent = self.skeleton.parent.get(name)
                base = world.get(parent, self.skeleton.rotation.get(parent, np.eye(3)))
                own = matrix_quat(base.T @ world[name])
                track = self.rotations[name]
                if track and track[-1] @ own < 0:
                    own = -own
                track.append(own)
                if name in self.shoulders:
                    self.shoulders[name].append(self.skeleton.node[name].translation)
            self.held.append(self.skeleton.node['Weapon Bone'].translation)
            self.times.append(start + (end - begin) * index / (count - 1))
            self.root.append(motions.translation('Bip01', time))
        for text, at in motions.keys.items():
            if text.startswith(f'{source}: ') and begin - 1e-3 <= at <= end + 1e-3:
                key = text.split(': ', 1)[1]
                if not reverse:
                    self.key(start + at - begin, f'{group}: {key}')
                elif key in reverse:
                    self.key(start + end - at, f'{group}: {reverse[key]}')
        self.clock = start + (end - begin) + 0.2

    def morrowind_ready(self, paces):
        """Give every drawn-weapon stance and gait already recorded Morrowind's own arms.

        Warband's ready poses carry the hands at the hips, which a first-person camera only
        shows as upper arms and elbows. Each cycle keeps its length, speed and footfalls, so
        the visible body stays in step.
        """
        begins = {text.split(': ')[0]: time for time, text in self.keys if text.endswith(': loop start')}
        ends = {text.split(': ')[0]: time for time, text in self.keys if text.endswith(': loop stop')}
        ways = {'forward': (0, 1, 0), 'back': (0, -1, 0), 'left': (-1, 0, 0), 'right': (1, 0, 0)}
        for group, start in begins.items():
            match = re.fullmatch(r'(idle|(?:walk|run|sneak)(forward|back|left|right))(1h|2c|2w|hh|ps|kt|dk)', group)
            if not match:
                continue
            kind, way, suffix = match.groups()
            # Morrowind has no stance for a shield with a spear, or for katanas.
            like = kind + {'ps': '1h', 'kt': '1h', 'dk': '2c'}.get(suffix, suffix)
            length = ends[group] - start
            loop_of = self.vanilla.span(like, 'loop start' if f'{like}: loop start' in self.vanilla.keys
                                        else 'start', 'loop stop' if f'{like}: loop stop' in self.vanilla.keys
                                        else 'stop')
            stand = self.vanilla.translation('Bip01', self.vanilla.span(f'idle{suffix}' if suffix in ('1h', '2c', '2w')
                                                                        else 'idle1h')[0])
            speed = paces[group][1] if way else 0.0
            direction = np.array(ways.get(way, (0, 0, 0)), float)
            for i, time in enumerate(self.times):
                if not start - 1e-4 <= time <= start + length + 1e-4:
                    continue
                at = loop_of[0] + (loop_of[1] - loop_of[0]) * min(max((time - start) / length, 0.0), 1.0)
                for name in self.animated:
                    node = self.skeleton.node[name]
                    q = self.vanilla.rotation(name, at)
                    q = matrix_quat(node.rotation) if q is None else q / np.linalg.norm(q)
                    track = self.rotations[name]
                    if i and track[i - 1] @ q < 0:
                        q = -q
                    track[i] = q
                    data = self.vanilla.tracks.get(name)
                    moved = data is not None and data.translations.keys is not None and len(data.translations.keys)
                    place = self.vanilla.translation(name, at) if moved else node.translation
                    if name in self.shoulders:
                        self.shoulders[name][i] = place
                    elif name == 'Weapon Bone':
                        self.held[i] = place
                height = self.vanilla.translation('Bip01', at)[2]
                self.root[i] = np.array([stand[0], stand[1], height]) + direction * speed * (time - start)

    def key(self, time, text):
        self.keys.append((time, text))

    def save(self, nif, path):
        keys = sorted(self.keys, key=lambda k: k[0])
        text = nif.NiTextKeyExtraData(keys=np.array(keys, dtype='<f,O'))
        out = nif.NiStream()
        out.root = nif.NiSequenceStreamHelper(extra_data=text)
        times = np.array(self.times, np.float32)[:, None]
        for name in self.animated:
            rotations = np.hstack([times, np.array(self.rotations[name], np.float32)])
            if name == 'Bip01':
                positions = np.hstack([times, np.array(self.root, np.float32)])
            elif name == 'Weapon Bone':
                positions = np.hstack([times, np.array(self.held, np.float32)])
            elif name in self.shoulders:
                positions = np.hstack([times, np.array(self.shoulders[name], np.float32)])
            else:
                positions = np.array([[0, *self.skeleton.node[name].translation]], np.float32)
            data = nif.NiKeyframeData(rotations=nif.NiRotData(keys=rotations),
                                      translations=nif.NiPosData(keys=positions))
            out.root.extra_datas.append(nif.NiStringExtraData(string_data=name))
            out.root.controllers.append(nif.NiKeyframeController(data=data, start_time=0.0,
                                                                  stop_time=float(times[-1, 0]), flags=12))
        path.parent.mkdir(parents=True, exist_ok=True)
        out.save(path)


# The engine shows walking steps more slowly (warbandcombat.hpp walkStrideStretch), so each
# step is made this much longer than Warband's.
WALK_STRIDE = 1.25
# How far the dai-katana's hands move in the shouldered stance: right, forward, up.
SHOULDER_SHIFT = np.array([6.0, 0.0, 0.0])
# Words in a Warband action's name that mean both hands hold the weapon.
THROWS = ('spear_windup', 'release_javelin')
TWO_HANDED = ('twohanded', 'greatsword', 'staff', 'polearm', 'shoulder')
# Morrowind group suffix, and Warband's suffixes for unarmed/one-handed, two-handed and polearm use.
CLASSES = ('', '1h', '2c', '2w', 'hh', 'ps')  # ps: a polearm carried with a shield
KATANA = ('kt', 'dk')  # katana and dai-katana, written to a file of their own


def loop(timeline, group, start, length):
    """Keys of a cycle that repeats as a whole."""
    for name in ('start', 'loop start'):
        timeline.key(start, f'{group}: {name}')
    for name in ('loop stop', 'stop'):
        timeline.key(start + length, f'{group}: {name}')


STANCES = {'': 'stand_man', '1h': 'stand_single', '2c': 'stand_greatsword', '2w': 'stand_staff',
           'ps': 'stand_single', 'kt': 'stand_resting', 'dk': 'stand_shoulder'}


def stride_of(gait, way):
    return WALK_STRIDE if gait == 'walk' and way in ('forward', 'back') else 1.0


def movement(timeline, paces, classes=CLASSES, follow=False):
    # `follow`: step exactly as the cycles already recorded in `paces`, as the first-person arms
    # must keep time with the body.
    # The engine plays a cycle at (actor speed / cycle speed). The cycle speed is the speed of
    # its planted foot, so the foot stays where it was put down.
    ways = (('forward', (0, 1, 0)), ('back', (0, -1, 0)), ('left', (-1, 0, 0)), ('right', (1, 0, 0)))
    names = {
        '': ('{g}_{w}', '{g}_{w}'),
        '1h': ('{g}_{w}_onehanded', '{g}_{w}_onehanded'),
        '2c': ('{g}_{w}_greatsword', '{g}_{w}_twohanded'),
        '2w': ('{g}_{w}_staff', '{g}_{w}_polearm'),
        'hh': ('{g}_{w}', '{g}_{w}'),  # Warband moves its legs the same way with fists up
        'ps': ('{g}_{w}_onehanded', '{g}_{w}_onehanded'),
    }
    names.update(kt=names['2c'], dk=names['2c'])
    for gait in ('walk', 'run'):
        for way, direction in ways:
            warband_way = 'backward' if way == 'back' else way
            for suffix in classes:
                pattern = names[suffix][way in ('left', 'right')]
                action = pattern.format(g=gait, w=warband_way)
                group = f'{gait}{way}{suffix}'
                # With fists up the arms stay still, as in Morrowind's fist stance.
                # A katana steps at the pace of the ordinary blade of its size.
                like = {'kt': '1h', 'dk': '2c'}.get(suffix)
                first = len(timeline.times)
                start, (length,) = timeline.add([action], direction, hold='idlehh' if suffix == 'hh' else None,
                                                pace=paces[group] if follow else
                                                paces[f'{gait}{way}{like}'] if like else None,
                                                stride=stride_of(gait, way), right_wrist=suffix == '')
                if not follow:
                    paces[group] = timeline.last_pace
                loop(timeline, group, start, length)
                falls = timeline.footfalls(first)
                for side, name in (('L', 'left'), ('R', 'right')):
                    # Just inside the loop, so that the key is always passed.
                    at = min(max(falls[side], length * 0.02), length * 0.98)
                    timeline.key(start + at, f'soundgen: {name}')
                if suffix == '' and way == 'forward':
                    print(f'  {action} footfalls: left {falls["L"] / length:.2f}, right {falls["R"] / length:.2f}')
    # Warband has a crouched walk forwards only; sidesteps keep Morrowind's.
    for way, action, direction in (('forward', 'walk_forward_crouch', (0, 1, 0)),
                                   ('back', 'walk_backward_crouch', (0, -1, 0))):
        for suffix in classes:
            # Warband keeps the weapon stance while crouch-walking.
            group = f'sneak{way}{suffix}'
            # The crouch leans the chest so far that the weapon leaves the first-person view.
            # Those arms come from the upright walk, at the crouch's pace.
            step = names[suffix][False].format(g='walk', w='backward' if way == 'back' else way)
            start, (length,) = timeline.add([step if follow else action], direction,
                                            arms=STANCES.get(suffix) if suffix and not follow else None,
                                            hold='idlehh' if suffix == 'hh' else None,
                                            pace=paces[group] if follow else None)
            if not follow:
                paces[group] = timeline.last_pace
            loop(timeline, group, start, length)


def stances(timeline, first_person=False, classes=CLASSES):
    for suffix, action in STANCES.items():
        # Standing with nothing drawn stays as Morrowind has it, for men and women.
        if suffix not in classes or not suffix:
            continue
        start, (length,) = timeline.add([action])
        loop(timeline, f'idle{suffix}', start, length)
    if first_person:
        return
    if '' in classes:
        start, (length,) = timeline.add(['crouch_pose'])
        loop(timeline, 'idlesneak', start, length)
    turns = {'1h': 'single', '2c': 'greatsword', '2w': 'staff', 'ps': 'single',
             'kt': 'greatsword', 'dk': 'greatsword'}
    for way in ('left', 'right'):
        for suffix, warband in turns.items():
            if suffix not in classes:
                continue
            start, (length,) = timeline.add([f'turn_{way}_{warband}'],
                                            arms=STANCES[suffix] if suffix == 'kt' else None)
            loop(timeline, f'turn{way}{suffix}', start, length)
    for suffix in classes:
        # Warband's jump spreads the arms wide. With one hand on a weapon (or none) they stay so, as
        # with nothing drawn; a grip with both hands is held by its stance.
        start, (up, air, land) = timeline.add(['jump', 'jump_loop', 'jump_end'], level=True,
                                              arms=None if suffix in ('', 'hh', '1h', 'kt') else STANCES[suffix])
        for name, at in (('start', 0), ('loop start', up), ('loop stop', up + air), ('stop', up + air + land)):
            timeline.key(start + at, f'jump{suffix}: {name}')


SWINGS = ('chop', 'slash', 'slashright', 'thrust')
# Engine group, its movement suffix, and Warband's actions for those swings.
WEAPONS = tuple(
    (group, suffix, [f'{warband}_{weapon}' for warband in ('overswing', 'slashleft', 'slashright', 'thrust')])
    for group, suffix, weapon in (('weapononehand', '', 'onehanded'), ('weapontwohand', '2c', 'twohanded'),
                                  ('weapontwowide', '2w', 'staff'))
) + (
    ('handtohand', 'hh', ['uppercut_fist', 'swingleft_fist', 'swingright_fist', 'direct_fist']),
    # Warband stabs one-handed with a spear behind a shield; its swings are the sword's.
    ('weaponpolearmshield', 'ps',
     ['overswing_onehanded', 'slashleft_onehanded', 'slashright_onehanded', 'thrust_onehanded']),
)


KATANA_WEAPONS = tuple(
    (group, suffix, [f'{warband}_{weapon}' for warband in ('overswing', 'slashleft', 'slashright', 'thrust')])
    for group, suffix, weapon in (('weaponkatana', 'kt', 'twohanded'), ('weapondaikatana', 'dk', 'twohanded'))
)


def attacks(timeline, weapons=WEAPONS):
    for group, _, actions in weapons:
        for kind, action in zip(SWINGS, actions):
            start, (ready, release) = timeline.add([f'ready_{action}', f'release_{action}'])
            side = 'L' if action == 'swingleft_fist' else 'R'
            hit = min(max(timeline.reach(f'release_{action}', side), 0.25), 0.85)
            marks = [('start', 0), ('min attack', ready * 0.5), ('max attack', ready),
                     ('min hit', ready + release * hit * 0.5), ('hit', ready + release * hit)]
            for size in ('large', 'medium', 'small'):
                marks += [(f'{size} follow start', ready + release * (hit + 0.05)),
                          (f'{size} follow stop', ready + release)]
            for name, at in marks:
                timeline.key(start + at, f'{group}: {kind} {name}')


# Keys of a draw, as the keys of a sheathe when it is played backwards.
SHEATHE = {'equip stop': 'unequip start', 'equip attach': 'unequip detach', 'equip start': 'unequip stop'}


# Every group that is drawn from and put on the back, with the motion it comes from.
BACK_DRAWS = (('weapontwohand', 'weapontwohand'), ('weapontwowide', 'weapontwowide'),
              ('weapontwowide', 'weaponpolearmshield'))


def back_draws(timeline, pairs=BACK_DRAWS):
    # Two-handed weapons, spears and staves are put away by drawing them backwards.
    for source, group in pairs:
        timeline.copy(source, group, 'equip start', 'equip stop', motions=timeline.back)
        timeline.copy(source, group, 'equip start', 'equip stop', reverse=SHEATHE, motions=timeline.back)


def katana_draws(timeline):
    for part in ('equip', 'unequip'):
        timeline.copy('weapononehand', 'weaponkatana', f'{part} start', f'{part} stop')
    back_draws(timeline, (('weapontwohand', 'weapondaikatana'),))


def recoils(timeline, weapons=WEAPONS):
    # The attacker's reaction: "blocked" off a shield, "parried" off a weapon.
    for _, suffix, actions in weapons:
        for kind, action in zip(SWINGS, actions):
            for result in ('blocked', 'parried'):
                start, (length,) = timeline.add([f'{result}_{action}'])
                timeline.key(start, f'warband{result}{kind}{suffix}: start')
                timeline.key(start + length, f'warband{result}{kind}{suffix}: stop')


def shield_heights(timeline, group, action):
    """Warband's lowered and raised shield poses, for the engine to blend by where the holder looks.

    Its keep action flags a vertical blend with variants 100 frames before and after.
    """
    _, resource, _, level = timeline.warband.actions[f'{action}_keep']
    for name, frame in (('down', level - 100), ('level', level), ('up', level + 100)):
        timeline.warband.actions[f'{action}_{name}'] = (0.1, resource, frame, frame)
        start, (length,) = timeline.add([f'{action}_{name}'])
        for key, at in {'down': (('aim down', start + length),),
                        'level': (('aim level low', start), ('aim level high', start + length)),
                        'up': (('aim up', start),)}[name]:
            timeline.key(at, f'{group}: {key}')


def guard(timeline, group, action):
    """Raise the guard into Warband's held pose.

    The action itself is only the start of the motion; the pose that is held is in its _keep
    action, and Warband blends from one to the other.
    """
    actions = timeline.warband.actions
    _, resource, begin, _ = actions[action]
    actions[f'{action}_ready'] = (0.02, resource, begin, begin)
    _, resource, begin, _ = actions[f'{action}_keep']
    actions[f'{action}_held'] = (0.1, resource, begin, begin)
    start, _ = timeline.add([f'{action}_ready'])
    held, (length,) = timeline.add([f'{action}_held'])
    if action == 'defend_shield':
        shield_heights(timeline, group, action)
    for name, at in (('start', start), ('loop start', held), ('brutal guard hold', held),
                     ('loop stop', held + length), ('stop', held + length)):
        timeline.key(at, f'{group}: {name}')


GUARDS = (('', 'onehanded'), ('2c', 'twohanded'), ('2w', 'staff'))


def blocks(timeline, guards=GUARDS):
    # Named by the side of the defender that is covered; "down" stops thrusts.
    for suffix, weapon in guards:
        for way in ('up', 'down', 'left', 'right'):
            warband = 'forward' if way == 'down' else way
            action = f'defend_{warband}_{weapon}'
            if action not in timeline.warband.actions:
                action = f'defend_{warband}_greatsword'
            guard(timeline, f'warbandblock{way}{suffix}', action)
    if guards is GUARDS:
        guard(timeline, 'warbandshield', 'defend_shield')


def kick(timeline):
    start, (length,) = timeline.add(['kick_right_leg'])
    for name, at in (('start', 0.0), ('hit', length * 0.45), ('stop', length)):
        timeline.key(start + at, f'brutal_kick: {name}')


# How long the point stays on the enemy after an overhead swing.
CHOP_HOLD = 3.5


# Our own first-person grab, hold and throw. The engine places the held object between the hands
# and turns a held head to face the player, so only the arms are posed here: wrist places are
# measured from the head (right, forward, up), and fingers point ahead.
HAND_POSES = {
    # name: (right wrist, right palm facing, left wrist, left palm facing); None leaves it down.
    'reach_solo': ((7, 40, -34), (-0.4, 0, -1), None, None),
    'hold_solo': ((11, 29, -23), (-0.35, 0, 1), None, None),
    'raise_solo': ((17, 10, -1), (-0.3, 1, 0.3), None, None),
    'throw_solo': ((8, 42, -12), (-0.2, 0.2, -1), None, None),
    'reach_dual': ((13, 38, -34), (-1, 0, 0), (-13, 38, -34), (1, 0, 0)),
    'hold_dual': ((14, 30, -24), (-1, 0, 0.45), (-14, 30, -24), (1, 0, 0.45)),
    'raise_dual': ((14, 17, 5), (-1, 0.2, 0.3), (-14, 17, 5), (1, 0.2, 0.3)),
    'throw_dual': ((10, 42, -10), (-1, 0, -0.3), (-10, 42, -10), (1, 0, -0.3)),
}


def grab(timeline):
    sk = timeline.skeleton
    begin = timeline.vanilla.span('idle')[0]
    idle = timeline.posed('idle')
    root = timeline.vanilla.translation('Bip01', begin)

    def frame_of(forward, normal):
        forward = forward / np.linalg.norm(forward)
        normal = normal - (normal @ forward) * forward
        normal = normal / np.linalg.norm(normal)
        return np.column_stack([forward, normal, np.cross(forward, normal)])

    def locals_of(world):
        result = {}
        for name in timeline.animated:
            parent = sk.parent.get(name)
            base = world.get(parent, sk.rotation.get(parent, np.eye(3)))
            result[name] = matrix_quat(base.T @ world[name])
        return result

    def carry(world, names):
        for name in timeline.animated:
            if name in names:
                world[name] = world[sk.parent[name]] @ sk.node[name].rotation

    def posed(spec, lift=0.0):
        world = dict(idle)
        for side, target, facing in (('R', spec[0], spec[1]), ('L', spec[2], spec[3])):
            if target is None:
                continue
            upper, fore, hand = (f'Bip01 {side} {part}' for part in ('UpperArm', 'Forearm', 'Hand'))
            place = timeline.placer(world)
            # With the arm hanging, the fingers point down and the palm faces the body.
            fingers = world[hand].T @ (place(f'Bip01 {side} Finger2') - place(hand))
            palm = world[hand].T @ np.array([-1.0 if side == 'R' else 1.0, 0.0, 0.0])
            head = place('Bip01 Head')
            timeline.reach_arm(world, place, side, head + np.array(target, float) + (0.0, 0.0, lift))
            ahead = np.array([-0.15 if side == 'R' else 0.15, 1.0, 0.1])
            normal = np.array(facing, float)
            if abs(normal @ ahead) > 0.9 * np.linalg.norm(normal) * np.linalg.norm(ahead):
                ahead = np.array([0.0, 0.3, 1.0])  # a palm that faces ahead has its fingers up
            carried = world[hand]  # as the arm left it
            world[hand] = frame_of(ahead, normal) @ frame_of(fingers, palm).T
            # Let the forearm take half of the hand's roll, so that the wrist does not wring.
            forearm = timeline.placer(world)
            axis = forearm(hand) - forearm(fore)
            axis = axis / np.linalg.norm(axis)
            was, now = carried @ palm, world[hand] @ palm
            was, now = was - (was @ axis) * axis, now - (now @ axis) * axis
            roll = np.arctan2(np.cross(was, now) @ axis, was @ now) / 2
            cross = np.array([[0, -axis[2], axis[1]], [axis[2], 0, -axis[0]], [-axis[1], axis[0], 0]])
            world[fore] = (np.eye(3) + np.sin(roll) * cross + (1 - np.cos(roll)) * cross @ cross) @ world[fore]
            carry(world, {n for n in timeline.animated if n.startswith(f'Bip01 {side} Finger')})
        return locals_of(world)

    down = locals_of(idle)

    def section(steps):
        """Append poses [(time, pose), ...], easing from each to the next; return the start."""
        start, end = timeline.clock, steps[-1][0]
        for i in range(int(round(end * FPS)) + 1):
            t = min(i / FPS, end)
            after = next(k for k, (at, _) in enumerate(steps) if at >= t - 1e-6 and k > 0)
            (t0, a), (t1, b) = steps[after - 1], steps[after]
            u = (t - t0) / (t1 - t0)
            u = u * u * (3 - 2 * u)
            for name in timeline.animated:
                qa, qb = a[name], b[name] if a[name] @ b[name] >= 0 else -b[name]
                q = qa * (1 - u) + qb * u
                q = q / np.linalg.norm(q)
                track = timeline.rotations[name]
                if track and track[-1] @ q < 0:
                    q = -q
                track.append(q)
                if name in timeline.shoulders:
                    parent = sk.parent.get(name)
                    base = idle.get(parent, sk.rotation.get(parent, np.eye(3)))
                    timeline.shoulders[name].append(sk.node[name].translation + base.T @ timeline.arm_offset)
            timeline.held.append(sk.node['Weapon Bone'].translation)
            timeline.times.append(start + t)
            timeline.root.append(root)
        timeline.clock = start + end + 0.2
        return start

    for size, (pickup, hold, lift, drop), (release, recover, stop) in (
            ('solo', (0.40, 1.2, 0.20, 0.22), (0.14, 0.72, 1.0)),
            ('dual', (0.46, 1.4, 0.24, 0.25), (0.27, 0.96, 1.33))):
        held = posed(HAND_POSES[f'hold_{size}'])
        breathed = posed(HAND_POSES[f'hold_{size}'], lift=0.8)
        reached = posed(HAND_POSES[f'reach_{size}'])
        raised = posed(HAND_POSES[f'raise_{size}'])
        thrown = posed(HAND_POSES[f'throw_{size}'])
        group = f'brutal_grab_{size}'
        for name, steps in (('pickup', [(0, down), (pickup * 0.43, reached), (pickup, held)]),
                            ('hold', [(0, held), (hold / 2, breathed), (hold, held)]),
                            ('raise', [(0, held), (lift, raised)]),
                            ('drop', [(0, held), (drop, down)])):
            start = section(steps)
            timeline.key(start, f'{group}: {name} start')
            timeline.key(start + steps[-1][0], f'{group}: {name} stop')
            if name == 'pickup':
                timeline.key(start + pickup * 0.43, f'{group}: pickup contact')
        start = section([(0, raised), (release, thrown), (recover, down), (stop, down)])
        for name, at in (('start', 0), ('release', release), ('recover', recover), ('stop', stop)):
            timeline.key(start + at, f'brutal_throw_{size}: {name}')


def settles(timeline):
    # Gekokujo's follow-up after a katana swing, holding the point on the enemy, then a
    # blend back into the ordinary stance.
    warband = timeline.warband
    for _, suffix, actions in KATANA_WEAPONS:
        side = warband.actions.get(f'release_{actions[1]}_continue')
        for kind, action in zip(SWINGS, actions):
            name = f'release_{action}_continue'
            if kind == 'thrust' or not warband.has(name):
                continue
            moves = [name]
            if kind == 'chop' and side:
                # The overhead's own follow-up is too short to show: end on the side swing's point.
                _, resource, _, end = side
                warband.actions['point_twohanded'] = (CHOP_HOLD, resource, end, end)
                moves.append('point_twohanded')
            begin = None
            for move in moves:
                start, (length,) = timeline.add([move])
                begin = start if begin is None else begin
                timeline.clock = start + length + 0.4  # the gap is blended across
            start, (length,) = timeline.add(['stand_resting_still' if suffix == 'kt' else 'stand_shoulder_still'])
            timeline.key(begin, f'warbandsettle{kind}{suffix}: start')
            timeline.key(start + length, f'warbandsettle{kind}{suffix}: stop')


def javelin(timeline):
    """Warband's javelin throw, for throwing a spear."""
    actions = timeline.warband.actions
    _, resource, begin, end = actions['ready_javelin']
    actions['spear_windup'] = (0.45, resource, begin, end)  # a quicker wind-up than Warband's
    start, (windup, release) = timeline.add(['spear_windup', 'release_javelin'])
    hit = min(max(timeline.reach('release_javelin', 'R'), 0.15), 0.6)
    for name, at in (('start', 0), ('release', windup + release * hit), ('stop', windup + release)):
        timeline.key(start + at, f'warbandthrow: {name}')
    return windup, release, hit


def katana(timeline, first_person, paces):
    actions = timeline.warband.actions
    for stance in ('stand_resting', 'stand_shoulder'):
        _, resource, begin, _ = actions[stance]
        actions[f'{stance}_still'] = (0.05, resource, begin, begin)
    movement(timeline, paces, KATANA, follow=first_person)
    stances(timeline, first_person, KATANA)
    attacks(timeline, KATANA_WEAPONS)
    katana_draws(timeline)
    blocks(timeline, (('kt', 'twohanded'), ('dk', 'twohanded')))
    recoils(timeline, KATANA_WEAPONS)
    settles(timeline)


# Where the Gekokujo module may be, in order of preference.
KATANA_MODULES = ('Gekokujo - Daimyo Edition 3.1', 'Gekokujo - Daimyo Edition')


def katana_module(warband):
    for name in KATANA_MODULES:
        module = warband / 'Modules' / name
        if (module / 'actions.txt').is_file():
            return module
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('warband', type=Path)
    parser.add_argument('morrowind', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--es3', type=Path, required=True)
    parser.add_argument('--back-draws', type=Path,
                        help='folder of xbase_anim(.1st).kf from a weapon sheathing animation mod')
    args = parser.parse_args()
    sys.path.insert(0, str(args.es3))
    from es3 import nif

    module = katana_module(args.warband)
    sets = [(Warband(args.warband), 'warband.kf')]
    if module:
        print(f'Katana animations from {module.name}')
        sets.append((Warband(args.warband, module), 'warband_katana.kf'))
    else:
        print('No Gekokujo module: katanas use the ordinary animations.')
    paces = {}  # (length, speed) of each moving cycle
    for warband, filename in sets:
        for skeleton, folder, arm_offset in (('xbase_anim.nif', 'xbase_anim', (0, 0, 0)),
                                             ('xbase_anim.1st.nif', 'xbase_anim.1st', (0, 14, 3))):
            first_person = folder.endswith('.1st')
            vanilla = Vanilla(nif, args.morrowind / skeleton.replace('.nif', '.kf'))
            timeline = Timeline(warband, Skeleton(nif, args.morrowind / skeleton), vanilla, arm_offset)
            if first_person:
                timeline.shoulders_at = np.zeros(3)
            timeline.back = args.back_draws and Vanilla(nif, args.back_draws / skeleton.replace('.nif', '.kf'))
            if filename != 'warband.kf':
                katana(timeline, first_person, paces)
            else:
                if first_person:
                    # The gaits are recorded for their timing and footfalls; the arms of every
                    # drawn-weapon cycle are then Morrowind's (morrowind_ready).
                    movement(timeline, paces, [suffix for suffix in CLASSES if suffix], follow=True)
                    stances(timeline, first_person=True)
                    grab(timeline)
                else:
                    movement(timeline, paces)
                    stances(timeline)
                for step in (attacks, back_draws, blocks, recoils, kick, javelin):
                    step(timeline)
            if first_person:
                timeline.morrowind_ready(paces)
            for actor in (folder, folder.replace('xbase_anim', 'xbase_anim_female')):
                target = args.output / 'Animations' / actor / filename
                timeline.save(nif, target)
                print(f'{target}: {len(timeline.times)} poses, {len(timeline.keys)} keys')


if __name__ == '__main__':
    main()
