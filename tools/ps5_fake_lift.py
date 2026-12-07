"""A lift with no game in it, for building and starting a whole PS5 title without game files.

Writes into OUT (default build/ps5-fake-lift) what recomp/gen.py would: layout.json and layout.h for one module
"main" at recomp/layout.py's FIRST_BASE, and that module's one chunk and function table, with a single empty
function. Also OUT/expected.json for build_game.py --expected. Then:

    python tools/ps5_fake_lift.py
    python tools/build_game.py --target ps5 --ps5-deps <deps> --gen build/ps5-fake-lift \\
        --expected build/ps5-fake-lift/expected.json --out build/ps5-fake --ps5-label XC2PS5-probe-<n>

The title links the whole runtime, reserves the guest's memory, reads xc2.ini and opens its log on the console, then
stops where it looks for the game's ExeFS (/data/XC2/exefs), with a notification. It holds nothing of the game and
may be shared like the probe titles.

Standard library only.
"""
import argparse
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FIRST_BASE = 0x7000000000   # recomp/layout.py
SIZE = 0x10000


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--out', type=Path, default=ROOT / 'build' / 'ps5-fake-lift')
    out = ap.parse_args().out.resolve()
    (out / 'main').mkdir(parents=True, exist_ok=True)
    note = '// A stand-in for the generator\'s output with no game in it (tools/ps5_fake_lift.py).'
    (out / 'layout.json').write_text(json.dumps([{'name': 'main', 'base': f'{FIRST_BASE:#x}', 'size': f'{SIZE:#x}'}]))
    (out / 'layout.h').write_text('\n'.join([note, '#pragma once', f'#define MOD_MAIN_BASE {FIRST_BASE:#x}ull',
                                             f'#define MOD_MAIN_SIZE {SIZE:#x}ull', '#define MOD_COUNT 1',
                                             '#define MOD_LIST(X) X(main, MAIN)', '']))
    fn = f'f_{FIRST_BASE:x}'
    (out / 'main' / 'chunk_000.c').write_text(f'{note}\n#include "cpu.h"\nvoid {fn}(Cpu *c) {{ (void)c; }}\n')
    (out / 'main' / 'main_table.c').write_text('\n'.join([
        note, '#include "cpu.h"', f'void {fn}(Cpu *c);', f'const uint64_t main_fn_addrs[] = {{{FIRST_BASE:#x}}};',
        f'const GuestFn main_fn_ptrs[] = {{{fn}}};', 'const uint64_t main_fn_count = 1;', '']))
    (out / 'main' / 'manifest.json').write_text(json.dumps({'chunks': ['chunk_000.c']}))
    (out / 'expected.json').write_text(json.dumps({'exefs_sha256': {'main': '0' * 64}, 'display_version': 'none'}))
    print(f'fake lift: {out}')


if __name__ == '__main__':
    main()
