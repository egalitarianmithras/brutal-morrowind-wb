#!/usr/bin/env python3
"""Zip the files from your own Warband install that an animation importer needs.

    python collect_warband.py "C:\\...\\steamapps\\common\\MountBlade Warband"

Picks Native's action list and every .brf that holds a skeleton or skeleton
animations. Nothing in the game folder is changed.
"""
import mmap
from pathlib import Path
import struct
import sys
import zipfile

SECTIONS = [struct.pack('<I', len(name)) + name for name in (b'skeleton_anim', b'skeleton')]
TEXT_FILES = ('actions.txt', 'skins.txt')


def has_animation(path):
    if path.stat().st_size == 0:
        return False
    with path.open('rb') as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
        return any(data.find(section) >= 0 for section in SECTIONS)


def collect(game, output):
    native = game / 'Modules' / 'Native'
    if not native.is_dir():
        raise SystemExit(f'Modules/Native not found in {game}. Pass the Warband game folder.')
    files = [native / name for name in TEXT_FILES if (native / name).is_file()]
    for folder in (game / 'CommonRes', native / 'Resource'):
        if folder.is_dir():
            files += sorted(p for p in folder.iterdir() if p.suffix.lower() == '.brf' and has_animation(p))
    # Optional: katana animations from the Gekokujo module.
    for name in ('Gekokujo - Daimyo Edition 3.1', 'Gekokujo - Daimyo Edition'):
        module = game / 'Modules' / name
        if (module / 'actions.txt').is_file():
            files.append(module / 'actions.txt')
            if (module / 'Resource').is_dir():
                files += sorted(p for p in (module / 'Resource').iterdir()
                                if p.suffix.lower() == '.brf' and has_animation(p))
            break
    with zipfile.ZipFile(output, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for path in files:
            archive.write(path, path.relative_to(game).as_posix())
            print(f'  {path.relative_to(game)}  ({path.stat().st_size / 1e6:.1f} MB)')
    print(f'Wrote {output} with {len(files)} files, {output.stat().st_size / 1e6:.1f} MB')


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    collect(Path(sys.argv[1]), Path('warband-animations.zip').resolve())
