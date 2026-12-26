#!/usr/bin/env python3
# Guard for runtime profile parity: verify game.profile_tsv(g) produces valid [program N]
# blocks and required fields (id, name, program_id, modules) for every game profile in dm/games/.
#
#   python dm/tools/test_game_profile.py [--game <title ID>...]
import argparse, re, sys
from pathlib import Path

DM = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(DM / 'games'))
import game  # noqa: E402

ap = argparse.ArgumentParser()
ap.add_argument('--game', action='append', help='title IDs to check (default: every profile)')
a = ap.parse_args()

fails = 0
checked = 0
for prof in sorted((DM / 'games').glob('*/game.tsv')):
    tid = prof.parent.name
    if not re.fullmatch(r'[0-9A-Fa-f]{16}', tid) or (a.game and tid not in a.game):
        continue
    g = game.load(tid)
    tsv = game.profile_tsv(g)
    blocks = []
    cur = None
    for ln in tsv.splitlines():
        if not ln or ln.startswith('#'):
            continue
        m = re.match(r'^\[program\s+(\d+)\]$', ln)
        if m:
            cur = {'program': m.group(1)}
            blocks.append(cur)
        elif cur is not None and '\t' in ln:
            k, v = ln.split('\t', 1)
            cur[k] = v
    if not blocks:
        print(f'{tid}: no [program N] blocks in profile_tsv')
        fails += 1
        continue
    for b in blocks:
        for req in ('id', 'name', 'program_id', 'modules'):
            if not b.get(req):
                print(f'{tid} program {b["program"]}: missing {req}')
                fails += 1
        checked += 1

print(f'guard: {checked} program(s) checked, {fails} with differences')
sys.exit(1 if fails else 0)
