"""Generates the whole game's code from YOUR OWN copy of Dragon Ball Z: Battle of Z.

  python generate_game_code.py --game "path/to/EBOOT.elf" --sdk "path/to/ps3recomp" [--out ../port] [--jobs N]

--game  the decrypted program of your own, unmodified USA disc copy (BLUS31314, version 01.00). The setup program in
        setup/BoZSetup makes this file (userdata/EBOOT.elf) from your disc folder or disc image.
--sdk   ps3recomp at commit 749182e with this repository's runtime/ folder copied over it.

The file is checked first. If it is not that exact program, nothing is generated. No game code is stored in this
project: everything written to <out>/recompiled and <out>/spu comes from your file. Do not share those folders.
Needs Python 3.11+ with the packages in ps3recomp's requirements.txt, and about 2 GB of free space.
"""
import argparse, hashlib, os, shutil, subprocess, sys
from pathlib import Path

GAME_SHA256 = '3be6cf064bd300c860d854cfb9b6fa31e306f6329b23b41ef68b4eda936f9bcf'

# SPU programs stored as plain data in the game's program: (name, file offset, size, start of the wrapped file's sha256)
SPU_JOBS = [
    ('cri_atom_job',          0xDB4380, 0x7400,  '4691497a7651'),
    ('cri_atom_decoder_job',  0xDA4500, 0xFE20,  'a26a2be4b53b'),
    ('axl_effect_tail_job',   0xD8C200, 0x14C0,  'dc083808fcbe'),
    ('battle_job_a',          0xD8D700, 0x16DC0, 'fd6215f2f975'),
    ('battle_job_b',          0xD67680, 0x17D40, 'd9ad1d0a16c5'),
    ('axl_effect_draw_job_c', 0xD7F400, 0xCE00,  '46a84d90f55a'),
    ('axl_effect_draw_job_d', 0xD5A180, 0xD500,  '7f0f9d9cef17'),
]


def run(what, *cmd):
    print(what + ' ...', flush=True)
    r = subprocess.run([sys.executable, *map(str, cmd)])
    if r.returncode:
        sys.exit(f'{what}: failed (exit code {r.returncode})')


def check_game(path):
    if not path.is_file():
        sys.exit(f'{path} does not exist. Give the EBOOT.elf made from your own copy of the game.')
    data = path.read_bytes()
    if data[:4] == b'SCE\0':
        sys.exit('This EBOOT is still encrypted. Run the setup program on your copy first and use its EBOOT.elf.')
    if hashlib.sha256(data).hexdigest() != GAME_SHA256:
        sys.exit('This is not the unmodified USA disc version (BLUS31314, 01.00). Nothing was generated.')
    print('Your copy of the game: OK')
    return data


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--game', required=True, type=Path)
    ap.add_argument('--sdk', required=True, type=Path)
    ap.add_argument('--out', type=Path, default=Path(__file__).resolve().parent.parent / 'port')
    ap.add_argument('--jobs', type=int, default=max(1, (os.cpu_count() or 2) // 2), help='processes (default: half the CPU)')
    ap.add_argument('--no-ppu', action='store_true', help='only check the game and write the small SPU programs')
    a = ap.parse_args()

    game = check_game(a.game)
    tools = a.sdk.resolve() / 'tools'
    if not (tools / 'ppu_lifter.py').is_file():
        sys.exit(f'{a.sdk} is not a ps3recomp folder (tools/ppu_lifter.py is missing).')
    if 'BOZ_SPU_HALT_RET' not in (tools / 'spu_lifter.py').read_text(encoding='utf-8'):
        sys.exit("Copy this repository's runtime/ folder over ps3recomp first.")
    out = a.out.resolve()
    work, code, jobs = out / 'generated_tables', out / 'recompiled', out / 'spu' / 'jobs'
    for d in (work, jobs):
        d.mkdir(parents=True, exist_ok=True)

    for name, off, size, sha in SPU_JOBS:
        raw, elf = jobs / (name + '.bin'), jobs / (name + '.elf')
        raw.write_bytes(game[off:off + size])
        run('SPU program ' + name, tools / 'wrap_spu_elf.py', raw, '--base', '0', '--entry', '0', '--out', elf)
        raw.unlink()
        if not hashlib.sha256(elf.read_bytes()).hexdigest().startswith(sha):
            sys.exit(f'{name}: unexpected result, is ps3recomp at commit 749182e?')

    run('Function list', tools / 'ppu_loader.py', a.game, '-o', work)
    imports = work / 'imports_named.json'
    run('System calls', tools / 'gen_imports.py', a.game, '-o', imports)
    functions = next(work.glob('*.functions.json'), None)
    if not functions:
        sys.exit('The function list was not written.')
    if a.no_ppu:
        return print('Done (without the main code).')

    # A finished folder is only replaced when this run succeeds.
    new = out / 'recompiled.new'
    if new.exists():
        sys.exit(f'{new} is left over from a stopped run. Delete it and start again.')
    run('Main code (several minutes, about 1.4 GB)', tools / 'ppu_lifter.py', a.game, '--functions', functions,
        '--hle-stubs', imports, '--chunk-lines', '150000', '--jobs', a.jobs, '-o', new)
    run('Matching the code to the runtime', Path(__file__).resolve().parent / 'fast_code.py', new)
    if code.exists():
        old = out / 'recompiled.old'
        if old.exists():
            sys.exit(f'{old} exists: move it away, then rename {new.name} to {code.name}.')
        code.rename(old)
    shutil.move(new, code)
    print(f'Done. The game\'s code is in {code}. Build it with port/build.bat.')


if __name__ == '__main__':
    main()
