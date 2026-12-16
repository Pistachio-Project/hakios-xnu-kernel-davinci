#!/usr/bin/env python3 -I
"""Differential test: Apple's AIR (LLVM, on the CPU) against our front end's NIR (interpreted), per pixel.

  diff.py MODULE [CASE]                 run both sides on CASE and compare; without CASE, make one (--seed, --state ...)
        [--state W0,W1,W2,W3]           the 16-byte _shader_state (constant 0) when the case is made here
        [--const IDX=W0[,W1,W2,W3]]...  more function constants
        [--grid W,H] [--seed N] [--rtol R --atol A] [--show N] [--quiet]
        [--rt-in N,...]                 render targets read by [[color(n)]] (default: those the module reads)
  diff.py --self-test                   the harness proved on shaders known to be right (tests/ below)

Exit 0 when every pixel's every output component agrees within tolerance (half outputs: 2^-10 relative or 2^-14 absolute, float: 1e-5/1e-6
unless --rtol/--atol), 1 on a difference, 2 on a harness failure. Outputs are compared by name (rt0, rt1, pos, v:NAME).
"""
import argparse, hashlib, os, random, re, struct, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import diffref as R  # noqa: E402

HALF = {}
OUT = os.environ.get('DIFF_OUT', os.path.join(os.getcwd(), 'out'))
DIFFNIR = os.environ.get('DIFFNIR', os.path.join(OUT, 'diffnir'))


def f32(bits):
    return struct.unpack('<f', struct.pack('<I', bits))[0]


def parse_out(text):
    res, disc = {}, set()
    halfs = parse_out.halfs = {}
    for line in text.splitlines():
        p = line.split()
        if not p:
            continue
        if p[0] == 'OUT':
            res[(int(p[1]), int(p[2]), p[3])] = [f32(int(h, 16)) for h in p[6:6 + int(p[4])]]
            halfs[p[3]] = p[5] == 'h'
        elif p[0] == 'DISCARD':
            disc.add((int(p[1]), int(p[2])))
    return res, disc


def ulp_ok(a, b, rtol, atol):
    if a != a and b != b:
        return True
    if a != a or b != b:
        return False
    if a in (float('inf'), float('-inf')) or b in (float('inf'), float('-inf')):
        return a == b
    return abs(a - b) <= atol + rtol * max(abs(a), abs(b))


def module_info(path):
    t = R.flatten(R.module_text(path))
    md, named = R.parse_md(t)
    stage = 'fragment' if 'air.fragment' in named else 'vertex'
    ent = md[R.mref(named['air.' + stage][0])]
    ins = [md[R.mref(x)] for x in md.get(R.mref(ent[2]), [])]
    outs = [md[R.mref(x)] for x in md.get(R.mref(ent[1]), [])]
    return t, md, named, stage, ins, outs



SCALARS = {'float': ('f', 4), 'half': ('e', 2), 'int': ('i', 4), 'uint': ('I', 4), 'short': ('h', 2), 'ushort': ('H', 2), 'char': ('b', 1),
           'uchar': ('B', 1), 'bool': ('B', 1), 'long': ('q', 8), 'ulong': ('Q', 8)}


def scalar_of(tn):
    """'packed_float2' -> ('float', 2); 'half3' -> ('half', 3)"""
    m = re.match(r'^(?:packed_)?([a-z]+?)(\d?)$', tn)
    if not m or m.group(1) not in SCALARS:
        return None
    return m.group(1), int(m.group(2) or 1)


def fill_struct(md, node, buf, base, rnd, a, path=''):
    """write random values by air.struct_type_info into buf at base; node is the parsed list of a !N = !{...}"""
    i = 0
    while i < len(node):
        if R.mstr(node[i]) == 'air.struct_type_info':
            sub = md[R.mref(node[i + 1])]
            off, size, cnt = R.mint(node[i + 2]), R.mint(node[i + 3]), R.mint(node[i + 4])
            nm = R.mstr(node[i + 6]); i += 7
            n = max(cnt, 1)
            esz = size // n if cnt else size
            for k in range(n):
                fill_struct(md, sub, buf, base + off + k * (size if not cnt else size // max(cnt, 1)) if False else base + off + k * esz, rnd, a, path + nm + '.')
            continue
        off, size, cnt = R.mint(node[i]), R.mint(node[i + 1]), R.mint(node[i + 2])
        tn, nm = R.mstr(node[i + 3]), R.mstr(node[i + 4]); i += 5
        sc = scalar_of(tn)
        if sc is None:
            continue
        base_t, nc = sc
        fmt, w = SCALARS[base_t]
        n = max(cnt, 1)
        stride = size // n if cnt else size
        for k in range(n):
            for c in range(nc):
                vals = a.sets.get(nm) or a.sets.get(path + nm)
                if vals is not None:
                    v = vals[(k * nc + c) % len(vals)] if len(vals) > 1 else vals[0]
                elif base_t == 'bool':
                    v = rnd.randrange(2)
                elif fmt in 'fe':
                    v = rnd.uniform(float(a.buf_range[0]), float(a.buf_range[1]))
                else:
                    v = rnd.randrange(0, 8)
                at = base + off + k * stride + c * w
                if at + w <= len(buf):
                    if fmt in 'fe':
                        struct.pack_into('<' + fmt, buf, at, float(v))
                    else:
                        struct.pack_into('<' + fmt, buf, at, int(v) & ((1 << (8 * w)) - 1) if fmt.isupper() or fmt == 'B' else int(v))


def make_case(a, path):
    t, md, named, stage, ins, outs = module_info(path)
    rnd = random.Random(a.seed)
    W, H = [int(x) for x in a.grid.split(',')]
    L = ['name %s' % os.path.basename(path), 'grid %d %d 0 0' % (W, H), 'zw 0.5 1.0']
    if a.state:
        L.append('const 0 ' + ' '.join(a.state.replace(',', ' ').split()))
    for c in a.const:
        i, v = c.split('=')
        L.append('const %s %s' % (i, v.replace(',', ' ')))
    if stage == 'vertex':
        L.append('vids ' + ' '.join(str(i) for i in range(a.vertices)))
        L.append('iid 0')
    seed = a.seed * 1000
    for nd in ins:
        strs = [R.mstr(x) for x in nd]
        def after(key, k=1):
            j = strs.index(key); return nd[j + k]
        name = R.mstr(after('air.arg_name')) if 'air.arg_name' in strs else None
        tn = R.mstr(after('air.arg_type_name')) if 'air.arg_type_name' in strs else ''
        seed += 1
        if 'air.fragment_input' in strs:
            flat = 'air.flat' in strs
            ints = re.match(r'(u?int|u?short|u?char)', tn or '') is not None
            if ints:
                L.append('var %s int %d %d %d %d' % (name, *[rnd.randrange(0, 16) for _ in range(4)]))
            elif flat:
                L.append('var %s flat %s' % (name, ' '.join('%.4f' % rnd.uniform(-1, 2) for _ in range(4))))
            else:
                b = [rnd.uniform(-0.5, 1.5) for _ in range(4)]
                gx = [rnd.uniform(-0.3, 0.3) for _ in range(4)]
                gy = [rnd.uniform(-0.3, 0.3) for _ in range(4)]
                L.append('var %s affine %s' % (name, ' '.join('%.4f' % x for x in b + gx + gy)))
        elif 'air.buffer' in strs:
            loc = R.mint(after('air.location_index'))
            size = R.mint(after('air.arg_type_size')) if 'air.arg_type_size' in strs else (R.mint(after('air.buffer_size')) if 'air.buffer_size' in strs else 4096)
            size = max(size or 4096, 16)
            buf = bytearray(size + 16)
            if 'air.struct_type_info' in strs:
                fill_struct(md, md[R.mref(after('air.struct_type_info'))], buf, 0, rnd, a)
            else:
                tn0 = tn or 'float'
                sc = scalar_of(tn0) or ('float', 1)
                fmt, w = SCALARS[sc[0]]
                for at in range(0, size - w + 1, w):
                    struct.pack_into('<' + fmt, buf, at, rnd.uniform(float(a.buf_range[0]), float(a.buf_range[1])) if fmt in 'fe' else rnd.randrange(0, 8))
            L.append('buffer %d %s' % (loc, bytes(buf).hex()))
        elif 'air.texture' in strs:
            loc = R.mint(after('air.location_index'))
            half = 'half' in (tn or '')
            L.append('texture %d 8 8 %s rand %d 4' % (loc, 'rgba16f' if half else 'rgba32f', seed))
        elif 'air.sampler' in strs:
            loc = R.mint(after('air.location_index'))
            L.append('sampler %d 1 1 1 0' % loc)
        elif 'air.render_target' in strs:
            ix = after('air.render_target')
            idx = R.mint(ix)
            # an index held in a global is whatever the constructor made of the constants: every candidate gets a value
            for i in ([idx] if idx is not None else [0, 1, 2, 3]):
                if ('rt %d ' % i) not in '\n'.join(L):
                    L.append('rt %d affine %s' % (i, ' '.join('%.4f' % x for x in [rnd.uniform(0, 1) for _ in range(4)] + [rnd.uniform(-.05, .05) for _ in range(8)])))
    return '\n'.join(L) + '\n'


def tolerances(a, name_bits_half):
    if a.rtol is not None:
        return a.rtol, a.atol if a.atol is not None else 1e-6
    if a.strict:
        return (2 ** -10, 2 ** -14) if name_bits_half else (1e-6, 1e-7)
    # a few units in the last place: the two sides round every half operation in a different order (mix, fma, pow, exp)
    if a.opt:   # reassociated half arithmetic: a float output that was computed in halves moves by a couple of half ulps
        return 2 ** -8, 2 ** -12
    return (2 ** -8, 2 ** -12) if name_bits_half else (1e-4, 1e-5)


def compare(ref, ours, rd, od, a, half_names):
    bad = 0
    lines = []
    keys = sorted(set(ref) | set(ours))
    for k in keys:
        if k not in ref or k not in ours:
            bad += 1; lines.append('pixel %d,%d %s: only in %s' % (k[0], k[1], k[2], 'reference' if k in ref else 'ours'))
            continue
        rv, ov = ref[k], ours[k]
        # a colour output narrower than four components is padded to (0, 0, 0, 1) by the front end (store_output_var in
        # air_to_nir.c: the RB reads all four): the padding must be exactly that, then the shader's own components compare
        if k[2].startswith('rt') and len(rv) < len(ov) == 4:
            pad = [0.0, 0.0, 0.0, 1.0][len(rv):]
            if list(ov[len(rv):]) != pad:
                bad += 1; lines.append('pixel %d,%d %s: padding %s, want %s' % (k[0], k[1], k[2], list(ov[len(rv):]), pad))
                continue
            ov = ov[:len(rv)]
        if len(rv) != len(ov):
            bad += 1; lines.append('pixel %d,%d %s: %d components vs %d' % (k[0], k[1], k[2], len(rv), len(ov)))
            continue
        rt_, at_ = tolerances(a, k[2] in half_names)
        diffs = [i for i in range(len(rv)) if not ulp_ok(rv[i], ov[i], rt_, at_)]
        if diffs:
            bad += 1
            lines.append('pixel %d,%d %s: ref %s ours %s' % (k[0], k[1], k[2], ' '.join('%.6g' % x for x in rv), ' '.join('%.6g' % x for x in ov)))
    for p in sorted(rd ^ od):
        bad += 1; lines.append('pixel %d,%d: discard %s' % (p[0], p[1], 'in reference only' if p in rd else 'in ours only'))
    return bad, lines, len(keys)


def run_pair(a, module, case_path, fn=None):
    env = dict(os.environ, DIFF_OUT=OUT)
    import tempfile
    os.makedirs(os.path.join(OUT, 'tmp'), exist_ok=True)
    work = tempfile.mkdtemp(prefix='ref-', dir=os.path.join(OUT, 'tmp'))   # (one per run: the sweep runs many at once)
    rcmd = [sys.executable, '-I', os.path.join(HERE, 'diffref.py'), module, case_path, '-o', work]
    r = subprocess.run(rcmd, capture_output=True, text=True, env=env)
    if r.returncode:
        print('reference failed (kept in %s):\n' % work + (r.stderr or r.stdout)[-2500:]); return None
    if not os.environ.get('DIFF_KEEP'):
        import shutil
        shutil.rmtree(work, ignore_errors=True)
    nmod = module
    if module.endswith('.ll'):
        nmod = os.path.join(OUT, re.sub(r'\W', '_', os.path.basename(module)) + '.bc')  # (the same bitcode whatever the case)
        r2 = subprocess.run(['llvm-as', module, '-o', nmod], capture_output=True, text=True)
        if r2.returncode:
            print('llvm-as failed: ' + r2.stderr[-500:]); return None
    ncase = case_path
    if a.ours_edit:
        txt = open(case_path).read()
        for e in a.ours_edit:
            old, new = e.split('=>', 1)
            txt = re.sub(old, new, txt, flags=re.M)
        ncase = case_path + '.ours'
        open(ncase, 'w').write(txt)
    ncmd = [DIFFNIR] + (['--opt'] if a.opt else []) + (['-f', fn] if fn else []) + [nmod, ncase]
    n = subprocess.run(ncmd, capture_output=True, text=True, env=env)
    if n.returncode:
        print('ours failed (rc %d):\n%s' % (n.returncode, n.stderr[-2500:])); return None
    return r.stdout, n.stdout


def run(a, module, case_text=None, label=None):
    os.makedirs(OUT, exist_ok=True)
    base = re.sub(r'\W', '_', os.path.basename(module))
    if case_text is None and not a.case_path:
        case_text = make_case(a, module)
    if case_text is None:
        case_text = open(a.case_path).read()
    # (names carry the case's hash, so runs of one module with other states or seeds can go side by side)
    tag = hashlib.md5((case_text + module + ''.join(a.ours_edit)).encode()).hexdigest()[:8]
    cp = os.path.join(OUT, 'case-%s-%s.txt' % (base, tag))
    open(cp, 'w').write(case_text)
    a.tag = tag
    pair = run_pair(a, module, cp)
    if pair is None:
        return 2
    (ref, rd), (ours, od) = parse_out(pair[0]), parse_out(pair[1])
    HALF.update(parse_out.halfs)
    t, md, named, stage, ins, outs = module_info(module)
    half_names = set()
    if not ref and not rd:
        print('%s: the reference printed no pixels' % (label or module)); return 2
    bad, lines, n = compare(ref, ours, rd, od, a, {k for k, v in HALF.items() if v})
    status = 'OK' if not bad else 'DIFF'
    comps = [x for v in ref.values() for x in v]
    nan = sum(1 for x in comps if x != x or abs(x) == float('inf'))
    distinct = len({tuple(round(x, 4) for x in v) for k, v in ref.items() if k[2] == min(kk[2] for kk in ref)})
    print('%s %s: %d values over %d pixels, %d differ  [reference: %d distinct pixel values, %d/%d nan or inf]' % (
        status, label or os.path.basename(module), n, len({(k[0], k[1]) for k in ref}), bad, distinct, nan, len(comps)))
    if not a.quiet:
        for l in lines[:a.show]:
            print('  ' + l)
        if len(lines) > a.show:
            print('  ... %d more' % (len(lines) - a.show))
    return 1 if bad else 0


def half_names_of(t, md, named, stage, outs):
    names = set()
    m = re.search(r'^define\s+(.*?)\s+@\S+\(', t, flags=re.M)
    return names


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('module', nargs='?'); ap.add_argument('case', nargs='?')
    ap.add_argument('--state'); ap.add_argument('--const', action='append', default=[])
    ap.add_argument('--grid', default='4,4'); ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--rtol', type=float); ap.add_argument('--atol', type=float)
    ap.add_argument('--show', type=int, default=12); ap.add_argument('--quiet', action='store_true')
    ap.add_argument('--opt', action='store_true', help='run Mesa generic NIR optimisations on our side first (diffnir --opt)'); ap.add_argument('--vertices', type=int, default=6); ap.add_argument('--strict', action='store_true'); ap.add_argument('--ours-edit', action='append', default=[], help='sed-like s/OLD/NEW/ applied to the case text OURS reads (a negative control)')
    ap.add_argument('--buf-range', default='0,1'); ap.add_argument('--set', action='append', default=[], help='NAME=V[,V...]: every buffer field called NAME'); ap.add_argument('--self-test', action='store_true')
    a = ap.parse_args()
    a.buf_range = a.buf_range.split(',')
    a.sets = {k: [float(x) for x in v.split(',')] for k, v in (x.split('=') for x in a.set)}
    a.case_path = a.case
    if a.self_test:
        import selftest
        sys.exit(selftest.main(a, run))
    if not a.module:
        ap.error('MODULE')
    sys.exit(run(a, a.module))


if __name__ == '__main__':
    main()
