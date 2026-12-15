#!/usr/bin/env python3 -I
"""Run the differential test over RenderBox's glyph chain at every _shader_state the chain's draw sites use (STATE.md), in parallel.

  chain-sweep.py [CHAIN_DIR] [--seeds N] [--grid W,H] [-j JOBS] [--only NAME]

CHAIN_DIR holds the extracted modules (*.air.bc). Prints one line per (function, state, seed): OK/DIFF, and for a DIFF the
command that reproduces it. Exit 1 if any DIFF.
"""
import argparse, concurrent.futures as cf, itertools, os, re, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
F = 0x226   # MTLPixelFormat 550 in word 2's low bits; 25 for filter_blur's other format


def states():
    S = {}
    S['plane_color_fragment'] = [(2, w1, F, 4) for w1 in (0, 0x8000)]
    S['plane__vertex'] = S['plane_color_fragment']
    S['path_distance_fragment'] = [(w0, w1, F, 4) for w0, w1 in ((0x1a, 0xf0000), (0x5a, 0xf8000))]
    S['path_distance_vertex'] = S['path_distance_fragment']
    S['path_interior_fragment'] = [(w0, w1, F, 4) for w0, w1 in ((0x18, 0xb0000), (0x58, 0xb8000))]
    S['path_interior_vertex'] = S['path_interior_fragment']
    acc = []
    for c, w3 in ((2, 0x44), (21, 0x46), (0, 0x65), (1, 0x65), (3, 0x65), (7, 0x65)):
        for rt in (0, 0x8000):
            acc.append((0x12, c << 16 | rt | 0x4000, F, w3))
    S['accumulator_color_fragment'] = acc
    S['filter_distance_fragment'] = [(0x1f | m << 16, w1, f, 0x24 if m >= 5 else 0x4) for m in (2, 3, 4, 5, 6) for w1 in (0, 0x8000) for f in (F, 0x19)]
    S['filter_blur_fragment'] = [(0x1e | (b | m) << 16, w1, f | e << 17, 0x64 if m == 9 else 0x4) for b in (0x3c0, 0x200) for m in (1, 3, 6, 9)
                                 for w1 in (0, 0x8000) for f in (F, 0x19) for e in (0, 1)]
    S['primitive_image_fragment'] = [(7 | k << 6 | mode << 16 | g << 28, 0, F, 0x14) for k in (0, 1, 2) for mode in (0, 1, 2, 3) for g in (0, 1)]
    S['primitive_image_vertex'] = [(7, 0, F, 0x14)]
    return S


def job(args):
    mod, st, seed, grid, rng, extra = args
    cmd = [sys.executable, '-I', os.path.join(HERE, 'diff.py'), mod, '--state', ','.join('0x%x' % x for x in st), '--seed', str(seed), '--grid', grid, '--buf-range', rng, '--show', '4'] + extra
    r = subprocess.run(cmd, capture_output=True, text=True)
    return cmd, r.returncode, r.stdout + r.stderr


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('chain', nargs='?', default=os.environ.get('CHAIN_DIR', '.'))
    ap.add_argument('--seeds', type=int, default=2); ap.add_argument('--grid', default='4,4'); ap.add_argument('-j', type=int, default=8)
    ap.add_argument('--only'); ap.add_argument('--opt', action='store_true'); ap.add_argument('--ranges', default='0,1;-2,2')
    a = ap.parse_args()
    jobs = []
    for name, sts in states().items():
        if a.only and a.only not in name:
            continue
        mod = os.path.join(a.chain, name + '.air.bc')
        for st, seed, rng in itertools.product(sts, range(1, a.seeds + 1), a.ranges.split(';')):
            jobs.append((mod, st, seed, a.grid, rng, ['--opt'] if a.opt else []))
    bad = skipped = ok = 0
    cover = {}
    with cf.ThreadPoolExecutor(a.j) as ex:
        for (cmd, rc, out) in ex.map(job, jobs):
            tag = '%s state=%s seed=%s range=%s' % (os.path.basename(cmd[3]), cmd[5], cmd[7], cmd[11])
            m = re.search(r'\[reference: (\d+) distinct pixel values, (\d+)/(\d+) nan', out)
            cov = cover.setdefault(os.path.basename(cmd[3]).replace('.air.bc', ''), [0, 0, 0, 0])
            cov[0] += 1
            if m:
                cov[1] += int(m.group(1)) > 1; cov[2] += int(m.group(2)) * 2 > int(m.group(3))
            if rc == 0:
                ok += 1
            elif rc == 1:
                bad += 1; print('DIFF', tag); print('   ' + out.replace('\n', '\n   ')); print('   repro: ' + ' '.join(cmd))
            else:
                skipped += 1; print('FAIL', tag, out.strip().splitlines()[-1][:200] if out.strip() else '')
    print('coverage (runs / runs whose reference output varies across pixels / runs mostly nan):')
    for k, v in cover.items():
        print('  %-30s %4d %4d %4d' % (k, v[0], v[1], v[2]))
    print('chain-sweep: %d runs: %d agree, %d differ, %d did not run' % (len(jobs), ok, bad, skipped))
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
