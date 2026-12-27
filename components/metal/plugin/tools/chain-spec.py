#!/usr/bin/env python3 -I
"""Host compile of a RenderBox function as the phone's pipeline specialises it (the 16-byte _shader_state constant).

The plug-in hands the compiler a pipeline's function constants as -[MTLFunction specializationAirScript] gives them
(HakiosMetalCA.m: hm_script_constants), the 16-byte uint4 included (hakios_metal_constant.bits/bits_hi; before, hm_data_type_bytes
dropped it and the front end refused a 128-bit load).  This drives tools/sweep (built by tools/chain-build.sh) with the same values:

  chain-spec.py build [OUT]                      build OUT/sweep (default ./chain-out)
  chain-spec.py words FN --state W0,W1,W2,W3     compile FN (a function of the library, or a .air.bc file) and print its words
        [--lib default.metallib] [--vertex V.air.bc --format N] [--listing] [--sweep PATH] [--index 0]
  chain-spec.py words FN --script SCRIPT.bin     the same with every constant of a specialisation script
  chain-spec.py hex2bin LOG OUT NAME             the "rbtrace: script NAME at OFF HEX" lines of a phone log into a script file
  chain-spec.py parity [--sweep PATH] DIR        the phone-vs-host table below, for the extracted modules in DIR (chain/*.air.bc)
  chain-spec.py find FN WORDS [--sweep PATH]     the states (mode bits of word 0, flags, word 2 bit 17) that give WORDS words

Calls of a visible function nothing links (RenderBox's custom_blend, behind has_custom_blend) are undef in these runs
(HAKIOS_METAL_UNLINKED_UNDEF=1, which this tool sets): Apple's specialisation folds that branch away, the front end does not.
"""
import argparse, collections, concurrent.futures as cf, os, re, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
LIB = os.path.join(os.environ.get('IOS') or os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', '..', '..', 'ios27'), 'image-tree-full/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib')
# fragment words the phone's "ir3:" lines report (logs 232247.. : only stages of 300 words or more, or with spills, are logged)
PHONE = {'filter_blur_fragment': {256, 288, 384, 416, 512, 544}, 'filter_distance_fragment': {352}, 'primitive_image_fragment': {320}}


def sweep_cmd(a, fn, extra=()):
    sw = a.sweep or os.path.join('chain-out', 'sweep')
    c = [sw]
    if os.path.exists(fn):
        c += ['-a', fn]
    else:
        c += ['-f', fn, a.lib]
    if getattr(a, 'vertex', None):
        c += ['-p', a.vertex, '-F', str(a.format)]
    return c + list(extra)


def state_args(state, index=0):
    return ['-s', '%d=%s' % (index, state)]


def compile_words(a, fn, state, listing=False):
    env = dict(os.environ, HAKIOS_METAL_UNLINKED_UNDEF='1')
    if listing:
        env['IR3_SHADER_DEBUG'] = 'disasm'
        env['SWEEP_LISTING'] = '1'
    o = subprocess.run(sweep_cmd(a, fn, state_args(state, a.index)), capture_output=True, text=True, env=env)
    out = o.stdout + o.stderr
    m = re.search(r'(\d+) instruction words', out) or re.search(r'fragment (\d+) words', out)
    return (int(m.group(1)) if m else None), out


def enum_states(fn):
    """The bits that matter to RenderBox's glyph-chain functions: mode (word 0 bits 16..19), flags (20, 21), word 2 bit 17,
    word 0 bit 27/6..13 (primitive_image), word 1 bit 30."""
    sts = []
    for mode in range(16):
        for fl in range(4):
            for e in range(2):
                sts.append((mode << 16 | fl << 20, 0, e << 17, 0))
    if fn.startswith('primitive_image'):
        sts = [(m << 6 | f << 13 | g << 27, 0, e << 17, 0) for m in range(8) for f in range(2) for g in range(2) for e in range(2)] + \
              [(1 << b, 0, 0, 0) for b in range(32)]
    return sts


def cmd_words(a):
    st = a.state
    if a.script:
        sys.exit('words --script: pass the script as -S to the sweep (SCRIPT.bin): %s' % ' '.join(sweep_cmd(a, a.fn, ['-S', a.script])))
    w, out = compile_words(a, a.fn, st, a.listing)
    print(out if a.listing else next((l for k in ('instruction words', 'REFUSED', 'fragment') for l in out.splitlines() if k in l), out.strip()[-200:]))
    sys.exit(0 if w is not None else 1)


def cmd_find(a):
    sts = enum_states(os.path.basename(a.fn).split('.')[0])
    with cf.ThreadPoolExecutor(8) as ex:
        r = list(ex.map(lambda s: compile_words(a, a.fn, '%d,%d,%d,%d' % s)[0], sts))
    hit = [s for s, w in zip(sts, r) if w == a.words]
    print('%d of %d states give %d words' % (len(hit), len(sts), a.words))
    for s in hit[:8]:
        print('  --state %d,%d,%d,%d   (0x%x,0x%x,0x%x,0x%x)' % (s + s))
    return 0 if hit else 1


def cmd_parity(a):
    bad = 0
    for fn, want in PHONE.items():
        path = os.path.join(a.dir, fn + '.air.bc')
        sts = enum_states(fn)
        with cf.ThreadPoolExecutor(8) as ex:
            r = list(ex.map(lambda s: compile_words(a, path, '%d,%d,%d,%d' % s)[0], sts))
        got = collections.Counter(w for w in r if w is not None)
        ok = want <= set(got)
        bad += 0 if ok else 1
        print('%-26s phone %-34s host reaches %s -> %s' % (fn, sorted(want), sorted(got), 'PARITY' if ok else 'NOT REPRODUCED'))
    return 1 if bad else 0


def cmd_hex2bin(a):
    chunks = {}
    for line in open(a.log, errors='replace'):
        m = re.search(r'rbtrace: script (\S+) at (\d+) ([0-9a-f]+)\s*$', line)
        if m and m.group(1) == a.name:
            chunks[int(m.group(2))] = bytes.fromhex(m.group(3))
    data = b''.join(chunks[k] for k in sorted(chunks))
    open(a.out, 'wb').write(data)
    print('%s: %d bytes' % (a.out, len(data)))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest='cmd', required=True)
    b = sub.add_parser('build'); b.add_argument('out', nargs='?', default='chain-out')
    for name in ('words', 'find', 'parity'):
        s = sub.add_parser(name)
        s.add_argument('--sweep'); s.add_argument('--lib', default=LIB); s.add_argument('--vertex'); s.add_argument('--format', type=int, default=0)
        s.add_argument('--index', type=int, default=0)
        if name == 'words':
            s.add_argument('fn'); s.add_argument('--state', default='0,0,0,0'); s.add_argument('--script'); s.add_argument('--listing', action='store_true')
        elif name == 'find':
            s.add_argument('fn'); s.add_argument('words', type=int)
        else:
            s.add_argument('dir')
    h = sub.add_parser('hex2bin'); h.add_argument('log'); h.add_argument('out'); h.add_argument('name')
    a = p.parse_args()
    if a.cmd == 'build':
        sys.exit(subprocess.call([os.path.join(HERE, 'chain-build.sh'), a.out]))
    sys.exit({'words': cmd_words, 'find': cmd_find, 'parity': cmd_parity, 'hex2bin': cmd_hex2bin}[a.cmd](a) or 0)


main()
