# build a private libair.a from TREE's components/metal/plugin/tools/mesa/air, with the host Mesa build's own flags
# usage: python3 -I mklibair.py TREE OUTDIR
import json, os, shlex, subprocess, sys
M = sys.argv[3] if len(sys.argv) > 3 else os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', '..', '..', 'xnu-12377-hakios-deps/build/mesa-host/build')
tree, out = sys.argv[1], os.path.abspath(sys.argv[2])
air = os.path.join(tree, 'components/metal/plugin/tools/mesa/air')
os.makedirs(out + '/src/compiler/air', exist_ok=True)
objs = []
for e in json.load(open(M + '/compile_commands.json')):
    if 'libair.a.p' not in e.get('output', ''):
        continue
    a = shlex.split(e['command'])
    src = os.path.basename(e['file'])
    o = os.path.join(out, src + '.o')
    n = []
    skip = False
    for i, x in enumerate(a):
        if skip: skip = False; continue
        if x == '-o': n += ['-o', o]; skip = True; continue
        if x in ('-MD', '-MQ', '-MF'):
            if x != '-MD': skip = True
            continue
        if x == '-I../mesa-25.0.7/src/compiler/air': x = '-I' + air
        if x.endswith('/' + src) and x == e['file'] or x == '../mesa-25.0.7/src/compiler/air/' + src: x = os.path.join(air, src)
        n.append(x)
    subprocess.run(['nice', '-n', '19'] + n, cwd=M, check=True)
    objs.append(o)
subprocess.run(['ar', 'rcs', out + '/src/compiler/air/libair.a'] + objs, check=True)
print(out + '/src/compiler/air/libair.a')
