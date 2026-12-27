#!/usr/bin/env python3 -I
"""The REFERENCE side of the differential harness: Apple's specialised AIR, run on this CPU through LLVM.

  diffref.py MODULE CASE [-o BUILDDIR] [--keep]      print the reference's OUT lines for CASE

MODULE is a .air.bc (Apple's bitcode, wrapped or not; read by our reader and printed as LLVM text with air2nir --ll), or a .ll.
What this does to the module, all of it text so it can be read in BUILDDIR/ref.ll:
  - the target and every address space dropped (one flat memory), so the host's clang takes it
  - the function constants set: the case's `const IDX w0 [w1 w2 w3]` become the initializers of the air.fc_initializer
    globals, and the module's own air.static_init constructor (which derives the specialised predicates from them, as Apple's
    specialiser leaves it) is called before the first pixel
  - every air.* function the module declares DEFINED here, in LLVM IR (the table below), with Metal's semantics; the ones that
    need the pixel's neighbours (dfdx, dfdy, fwidth, implicit-lod sampling) or a texture call into rt.cpp, which runs the
    four lanes of a quad as coroutines. A declaration with no entry is an error that names it (extend STUBS).
  - a wrapper diff_lane(ctx, x, y, lane) that builds the entry point's arguments from the case (varyings, position, buffers,
    textures, samplers, [[color(n)]] reads) by its air.* argument metadata, calls it and prints its outputs.
What it does NOT do: it does not use our front end or Mesa in any way; LLVM decides what the module means.
"""
import argparse, os, re, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
AIR2NIR = os.environ.get('AIR2NIR', os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', '..', '..', 'xnu-12377-hakios-deps/build/mesa-host/build/src/compiler/air/air2nir'))
OUT = os.environ.get('DIFF_OUT', os.path.join(os.getcwd(), 'out'))


def die(m):
    sys.exit('diffref: ' + m)


# ------------------------------------------------------------------------------------------------------ small LLVM-type helpers
def split_top(s, sep=','):
    out, depth, cur, q = [], 0, '', False
    for ch in s:
        if ch == '"':
            q = not q
        if not q:
            if ch in '<{([':
                depth += 1
            elif ch in '>})]':
                depth -= 1
            elif ch == sep and depth == 0:
                out.append(cur.strip()); cur = ''; continue
        cur += ch
    if cur.strip():
        out.append(cur.strip())
    return out


TY = re.compile(r'^(<\d+ x [a-z0-9]+>|<\{.*?\}>|\{.*?\}|ptr|[a-z][a-z0-9]*)')


def first_type(s):
    m = TY.match(s.strip())
    return m.group(1) if m else None


def ty_parts(t):
    """'<4 x half>' -> (4, 'half'); 'float' -> (1, 'float')"""
    m = re.match(r'<(\d+) x ([a-z0-9]+)>$', t)
    return (int(m.group(1)), m.group(2)) if m else (1, t)


def vt(n, b):
    return '<%d x %s>' % (n, b) if n > 1 else b


def suffix(n, b):
    s = {'half': 'f16', 'float': 'f32', 'double': 'f64'}.get(b, b)
    return ('v%d' % n if n > 1 else '') + s


# ------------------------------------------------------------------------------------------------------ module text
def module_text(path):
    if path.endswith('.ll'):
        return open(path).read()
    r = subprocess.run([AIR2NIR, '--ll', path], capture_output=True, text=True)
    if r.returncode != 0 or 'define ' not in r.stdout:
        die('air2nir --ll %s failed: %s' % (path, (r.stderr or r.stdout)[:300]))
    return r.stdout


def flatten(t):
    t = re.sub(r'\s*addrspace\(\d+\)', '', t)
    t = re.sub(r'^target (triple|datalayout) = .*\n', '', t, flags=re.M)
    t = re.sub(r', section "[^"]*"', '', t)
    t = re.sub(r' section "[^"]*"', '', t)
    t = re.sub(r'^@llvm\.(compiler\.used|global_ctors) = .*\n', '', t, flags=re.M)
    t = t.replace(' externally_initialized', '')
    t = re.sub(r'addrspacecast \((ptr @[^ ]+) to ptr\)', r'\1', t)
    return t


def parse_md(t):
    md = {}
    for m in re.finditer(r'^!(\d+) = (?:distinct )?!\{(.*)\}\s*$', t, flags=re.M):
        md[int(m.group(1))] = split_top(m.group(2))
    named = {}
    for m in re.finditer(r'^!(air\.[a-z_]+) = !\{(.*)\}\s*$', t, flags=re.M):
        named[m.group(1)] = split_top(m.group(2))
    return md, named


def mstr(x):
    m = re.match(r'^!"(.*)"$', x)
    return m.group(1) if m else None


def mint(x):
    m = re.match(r'^i\d+ (-?\d+)$', x)
    return int(m.group(1)) if m else None


def mref(x):
    m = re.match(r'^!(\d+)$', x)
    return int(m.group(1)) if m else None


def msym(x):
    m = re.match(r'^ptr (?:addrspace\(\d+\) )?@(\S+)$', x.strip())
    return m.group(1) if m else None


# ------------------------------------------------------------------------------------------------------ air.* definitions
LLVM1 = {'fast_fabs': 'fabs', 'fabs': 'fabs', 'fast_sqrt': 'sqrt', 'sqrt': 'sqrt', 'fast_floor': 'floor', 'floor': 'floor', 'fast_trunc': 'trunc',
         'trunc': 'trunc', 'fast_ceil': 'ceil', 'ceil': 'ceil', 'fast_exp2': 'exp2', 'exp2': 'exp2', 'fast_log2': 'log2', 'log2': 'log2',
         'fast_exp': 'exp', 'exp': 'exp', 'fast_log': 'log', 'log': 'log', 'fast_sin': 'sin', 'sin': 'sin', 'fast_cos': 'cos', 'cos': 'cos',
         'fast_rint': 'rint', 'rint': 'rint', 'round': 'round'}
LLVM2 = {'fast_fmax': 'maximum', 'fmax': 'maximum', 'fast_fmin': 'minimum', 'fmin': 'minimum', 'fast_pow': 'pow', 'pow': 'pow',
         'fast_powr': 'pow', 'powr': 'pow'}


def convert_body(name, ret, args):
    m = re.match(r'air\.convert\.([fsu])\.([a-z0-9]+)\.([fsu])\.([a-z0-9]+)$', name)
    if not m:
        return None
    dk, dt, sk, st = m.groups()
    rn, rb = ty_parts(ret); an, ab = ty_parts(args[0])
    isf = lambda b: b in ('half', 'float', 'double')
    w = lambda b: {'half': 16, 'float': 32, 'double': 64}.get(b) or int(b[1:])
    x = '%a0'
    if isf(rb) and isf(ab):
        op = 'fpext' if w(rb) > w(ab) else 'fptrunc' if w(rb) < w(ab) else None
        return '  %%r = %s %s %s to %s\n' % (op, args[0], x, ret) if op else '  %%r = bitcast %s %s to %s\n' % (args[0], x, ret)
    if isf(rb):
        return '  %%r = %s %s %s to %s\n' % ('sitofp' if sk == 's' else 'uitofp', args[0], x, ret)
    if isf(ab):
        if rb == 'i1':
            return '  %%r = fcmp une %s %s, %s\n' % (args[0], x, 'zeroinitializer' if an > 1 else '0.0')
        return '  %%r = %s %s %s to %s\n' % ('fptosi' if dk == 's' else 'fptoui', args[0], x, ret)
    if rb == 'i1':
        return '  %%r = icmp ne %s %s, %s\n' % (args[0], x, 'zeroinitializer' if an > 1 else '0')
    if w(rb) > w(ab):
        return '  %%r = %s %s %s to %s\n' % ('sext' if sk == 's' else 'zext', args[0], x, ret)
    if w(rb) < w(ab):
        return '  %%r = trunc %s %s to %s\n' % (args[0], x, ret)
    return '  %%r = bitcast %s %s to %s\n' % (args[0], x, ret)


def stub(name, ret, args):
    """The body (text between the braces) of air.* function `name`, or None."""
    op = name.split('.')[1]
    rn, rb = ty_parts(ret) if ret != 'void' else (1, 'void')
    sfx = suffix(rn, rb)
    if name.startswith('air.convert.'):
        b = convert_body(name, ret, args)
        return b + '  ret %s %%r\n' % ret if b else None
    if op in LLVM1 and len(args) == 1:
        return '  %%r = call %s @llvm.%s.%s(%s %%a0)\n  ret %s %%r\n' % (ret, LLVM1[op], sfx, ret, ret)
    if op in ('rsqrt', 'fast_rsqrt'):
        one = 'splat (%s 1.0)' % rb if rn > 1 else '1.0'
        return '  %%s = call %s @llvm.sqrt.%s(%s %%a0)\n  %%r = fdiv %s %s, %%s\n  ret %s %%r\n' % (ret, sfx, ret, ret, one, ret)
    if op in ('fast_fract', 'fract'):
        return '  %%f = call %s @llvm.floor.%s(%s %%a0)\n  %%r = fsub %s %%a0, %%f\n  ret %s %%r\n' % (ret, sfx, ret, ret, ret)
    if op in ('saturate', 'fast_saturate'):
        z = 'zeroinitializer' if rn > 1 else '0.0'
        o = 'splat (%s 1.0)' % rb if rn > 1 else '1.0'
        return '  %%t = call %s @llvm.maximum.%s(%s %%a0, %s %s)\n  %%r = call %s @llvm.minimum.%s(%s %%t, %s %s)\n  ret %s %%r\n' % (ret, sfx, ret, ret, z, ret, sfx, ret, ret, o, ret)
    if op in LLVM2 and len(args) == 2:
        return '  %%r = call %s @llvm.%s.%s(%s %%a0, %s %%a1)\n  ret %s %%r\n' % (ret, LLVM2[op], sfx, ret, ret, ret)
    if op in ('fmax3', 'fmin3', 'fast_fmax3', 'fast_fmin3'):
        f = 'maximum' if 'max' in op else 'minimum'
        return ('  %%t = call %s @llvm.%s.%s(%s %%a0, %s %%a1)\n  %%r = call %s @llvm.%s.%s(%s %%t, %s %%a2)\n  ret %s %%r\n' % (ret, f, sfx, ret, ret, ret, f, sfx, ret, ret, ret))
    if op in ('fma', 'fast_fma'):
        return '  %%r = call %s @llvm.fma.%s(%s %%a0, %s %%a1, %s %%a2)\n  ret %s %%r\n' % (ret, sfx, ret, ret, ret, ret)
    if op in ('clamp', 'fast_clamp') and rb in ('half', 'float'):
        return ('  %%t = call %s @llvm.maximum.%s(%s %%a0, %s %%a1)\n  %%r = call %s @llvm.minimum.%s(%s %%t, %s %%a2)\n  ret %s %%r\n' % (ret, sfx, ret, ret, ret, sfx, ret, ret, ret))
    if op == 'mix':
        return '  %%d = fsub %s %%a1, %%a0\n  %%m = fmul %s %%d, %%a2\n  %%r = fadd %s %%a0, %%m\n  ret %s %%r\n' % (ret, ret, ret, ret)
    if op == 'dot':
        n, b = ty_parts(args[0])
        s = '  %%s0 = fadd %s 0.0, 0.0\n' % b
        acc = '%s0'.replace('%s', '%s')
        body = ''
        prev = None
        for i in range(n):
            body += '  %%x%d = extractelement %s %%a0, i32 %d\n  %%y%d = extractelement %s %%a1, i32 %d\n  %%p%d = fmul %s %%x%d, %%y%d\n' % (i, args[0], i, i, args[0], i, i, b, i, i)
            body += '  %%s%d = fadd %s %s, %%p%d\n' % (i + 1, b, '0.0' if i == 0 else '%%s%d' % i, i)
        return body + '  ret %s %%s%d\n' % (ret, n)
    if op in ('dfdx', 'dfdy', 'fwidth'):
        n, b = ty_parts(ret)
        body = ''
        for i in range(n):
            e = '%%e%d' % i
            body += ('  %s = extractelement %s %%a0, i32 %d\n' % (e, ret, i)) if n > 1 else '  %s = bitcast %s %%a0 to %s\n' % (e, ret, ret)
            if b == 'half':
                body += '  %%f%d = fpext half %s to float\n' % (i, e); f = '%%f%d' % i
            else:
                f = e
            if op == 'fwidth':
                body += '  %%dx%d = call float @rt_ddx(ptr %%c, float %s)\n  %%dy%d = call float @rt_ddy(ptr %%c, float %s)\n' % (i, f, i, f)
                body += '  %%ax%d = call float @llvm.fabs.f32(float %%dx%d)\n  %%ay%d = call float @llvm.fabs.f32(float %%dy%d)\n  %%d%d = fadd float %%ax%d, %%ay%d\n' % (i, i, i, i, i, i, i)
            else:
                body += '  %%d%d = call float @rt_dd%s(ptr %%c, float %s)\n' % (i, 'x' if op == 'dfdx' else 'y', f)
            if b == 'half':
                body += '  %%h%d = fptrunc float %%d%d to half\n' % (i, i); d = '%%h%d' % i
            else:
                d = '%%d%d' % i
            body += '  %%v%d = insertelement %s %s, %s %s, i32 %d\n' % (i, ret, 'poison' if i == 0 else '%%v%d' % (i - 1), b, d, i) if n > 1 else ''
            if n == 1:
                return body.replace('  %c', '  %c') + '  ret %s %s\n' % (ret, d)
        return body + '  ret %s %%v%d\n' % (ret, n - 1)
    if op in ('all', 'any'):
        return '  %%r = call i1 @llvm.vector.reduce.%s.%s(%s %%a0)\n  ret i1 %%r\n' % ('and' if op == 'all' else 'or', suffix(*ty_parts(args[0])).replace('f', 'i').replace('vi', 'v') if False else 'v%di1' % ty_parts(args[0])[0], args[0])
    if name.startswith('air.normalize_function_constant_predicate'):
        return '  %%t = icmp ne %s %%a0, 0\n  %%r = zext i1 %%t to %s\n  ret %s %%r\n' % (args[0], ret, ret)
    if name == 'air.discard_fragment':
        return '  call void @rt_set_discard()\n  ret void\n'
    if name == 'air.fast_sincos.f32' or op == 'sincos':
        return ('  %%s = call %s @llvm.sin.%s(%s %%a0)\n  %%c2 = call %s @llvm.cos.%s(%s %%a0)\n  store %s %%c2, ptr %%a1\n  ret %s %%s\n' % (ret, sfx, ret, ret, sfx, ret, ret, ret))
    if name == 'air.get_null_texture_2d':
        return '  %r = call ptr @rt_null_tex(ptr %c)\n  ret ptr %r\n'
    if name == 'air.is_null_texture_2d':
        return '  %t = call i32 @rt_is_null_tex(ptr %c, ptr %a0)\n  %r = icmp ne i32 %t, 0\n  ret i1 %r\n'
    m = re.match(r'air\.get_(width|height|num_mip_levels)_texture_2d$', name)
    if m:
        f = {'width': 'rt_tex_w', 'height': 'rt_tex_h'}.get(m.group(1))
        if f:
            return '  %%r = call i32 @%s(ptr %%a0, i32 %%a1)\n  ret i32 %%r\n' % f
        return '  %r = call i32 @rt_tex_levels(ptr %a0)\n  ret i32 %r\n'
    m = re.match(r'air\.sample_texture_2d(_grad)?\.(v4f16|v4f32)$', name)
    if m:
        half = m.group(2) == 'v4f16'
        # plain: (tex, smp, coord, i1 has_offset, offset, i1 lod_is_level, lod_or_bias, min_lod, flags)
        # grad:  (tex, smp, coord, dPdx, dPdy, min_lod, i1 has_offset, offset, flags)
        b = '  %u = extractelement <2 x float> %a2, i32 0\n  %v = extractelement <2 x float> %a2, i32 1\n  %out = alloca [4 x float]\n'
        if m.group(1):
            b += ('  %ho = select i1 %a6, i32 1, i32 0\n  %o0 = extractelement <2 x i32> %a7, i32 0\n  %o1 = extractelement <2 x i32> %a7, i32 1\n'
                  '  %ox = mul i32 %o0, %ho\n  %oy = mul i32 %o1, %ho\n'
                  '  %gx0 = extractelement <2 x float> %a3, i32 0\n  %gx1 = extractelement <2 x float> %a3, i32 1\n'
                  '  %gy0 = extractelement <2 x float> %a4, i32 0\n  %gy1 = extractelement <2 x float> %a4, i32 1\n'
                  '  call void @rt_sample(ptr %a0, ptr %a1, float %u, float %v, i32 %ox, i32 %oy, i32 2, float 0.0, float %a5, float %gx0, float %gx1, float %gy0, float %gy1, ptr %out)\n')
        else:
            b += ('  %ho = select i1 %a3, i32 1, i32 0\n  %o0 = extractelement <2 x i32> %a4, i32 0\n  %o1 = extractelement <2 x i32> %a4, i32 1\n'
                  '  %ox = mul i32 %o0, %ho\n  %oy = mul i32 %o1, %ho\n  %mode = select i1 %a5, i32 1, i32 0\n'
                  '  call void @rt_sample(ptr %a0, ptr %a1, float %u, float %v, i32 %ox, i32 %oy, i32 %mode, float %a6, float %a7, float 0.0, float 0.0, float 0.0, float 0.0, ptr %out)\n')
        el = 'half' if half else 'float'
        for i in range(4):
            b += '  %%p%d = getelementptr [4 x float], ptr %%out, i32 0, i32 %d\n  %%l%d = load float, ptr %%p%d\n' % (i, i, i, i)
            if half:
                b += '  %%h%d = fptrunc float %%l%d to half\n' % (i, i)
            b += '  %%v%d = insertelement <4 x %s> %s, %s %%%s%d, i32 %d\n' % (i, el, 'poison' if i == 0 else '%%v%d' % (i - 1), el, 'h' if half else 'l', i, i)
        b += '  %%r0 = insertvalue { <4 x %s>, i8 } poison, <4 x %s> %%v3, 0\n  %%r1 = insertvalue { <4 x %s>, i8 } %%r0, i8 0, 1\n  ret { <4 x %s>, i8 } %%r1\n' % (el, el, el, el)
        return b
    return None


def rewrite_declares(t, needed):
    """Turn each `declare ... @air.*` into a definition; collect air.* names with no stub. Returns text, missing, runtime decls."""
    missing = []

    def sub(m):
        line = m.group(0)
        nm = re.search(r'@([\w.]+)\(', line).group(1)
        if not nm.startswith('air.'):
            return line
        head = re.match(r'declare\s+(.*?)\s+@[\w.]+\((.*)\)[^)]*$', line)
        ret = first_type(head.group(1))
        args = [first_type(a) for a in split_top(head.group(2))]
        if re.search(r'air\.visible_function|MTL_VISIBLE', line):
            return line
        body = stub(nm, ret, args)
        if body is None:
            missing.append(nm)
            return line
        params = ', '.join('%s %%a%d' % (a, i) for i, a in enumerate(args))
        body = body.replace('%c', '%c')
        pre = '  %c = load ptr, ptr @rt_ctx\n'
        return 'define internal %s @%s(%s) {\n%s%s}\n' % (ret, nm, params, pre, body)

    t = re.sub(r'^declare [^\n]*@air\.[^\n]*$', sub, t, flags=re.M)

    # an unlinked visible function (RenderBox's custom_blend): its call is undef, as the front end's host option has it
    def vis(m):
        line = m.group(0)
        nm = re.search(r'@([\w.]+)\(', line).group(1)
        head = re.match(r'declare\s+(.*?)\s+@[\w.]+\((.*)\)[^)]*$', line)
        ret = first_type(head.group(1))
        args = [first_type(a) for a in split_top(head.group(2))]
        params = ', '.join('%s %%a%d' % (a, i) for i, a in enumerate(args))
        rv = 'ret void' if ret == 'void' else 'ret %s undef' % ret
        return 'define internal %s @%s(%s) {\n  %s\n}\n' % (ret, nm, params, rv)

    t = re.sub(r'^declare [^\n]*(?:MTL_VISIBLE_FN_REF)[^\n]*$', vis, t, flags=re.M)
    return t, missing


RT_DECLS = '''
@rt_ctx = external global ptr
declare float @rt_pos(ptr, i32, i32, i32)
declare float @rt_var(ptr, ptr, i32, i32, i32)
declare float @rt_rtin(ptr, i32, i32, i32, i32)
declare i32 @rt_front(ptr)
declare ptr @rt_buf(ptr, i32)
declare ptr @rt_tex(ptr, i32)
declare ptr @rt_smp(ptr, i32)
declare i32 @rt_vid(ptr, i32)
declare i32 @rt_iid(ptr)
declare void @rt_out(i32, i32, ptr, i32, i32, ptr)
declare void @rt_discard(i32, i32)
declare void @rt_out_rt(i32, i32, i32, i32, i32, ptr)
declare float @rt_ddx(ptr, float)
declare float @rt_ddy(ptr, float)
declare void @rt_sample(ptr, ptr, float, float, i32, i32, i32, float, float, float, float, float, float, ptr)
declare i32 @rt_tex_w(ptr, i32)
declare i32 @rt_tex_h(ptr, i32)
declare i32 @rt_tex_levels(ptr)
declare ptr @rt_null_tex(ptr)
declare i32 @rt_is_null_tex(ptr, ptr)
declare void @rt_set_discard()
declare i32 @rt_take_discard()
declare float @llvm.fabs.f32(float)
declare float @llvm.sin.f32(float)
declare float @llvm.cos.f32(float)
'''


# ------------------------------------------------------------------------------------------------------ the case's constants
def case_consts(path):
    out = {}
    for line in open(path):
        line = line.split('#')[0].split()
        if line and line[0] == 'const':
            out[int(line[1], 0)] = [int(x, 0) for x in line[2:]]
    return out


ZTYPE = r'(<\d+ x [a-z0-9]+>|<\{[^}]*\}>|\{[^}]*\}|\[\d+ x [^\]]+\]|ptr|half|float|double|i\d+)'


def zero_of(ty):
    if ty[0] in '<{[':
        return 'zeroinitializer'
    return {'ptr': 'null', 'half': '0.0', 'float': '0.0', 'double': '0.0', 'i1': 'false'}.get(ty, '0')


def zero_undef(t):
    """undef and poison are read as zero, as our side reads an undefined NIR value: the two sides then agree on what a value nothing wrote is
    (the specialised modules leave some varyings of a branch unwritten; LLVM would hand back whatever the stack held)."""
    t = re.sub(r'\b' + ZTYPE + r' (?:undef|poison)\b', lambda m: '%s %s' % (m.group(1), zero_of(m.group(1))), t)

    # ...and private memory (an alloca) starts as zeros, as the NIR side's scratch does
    def alloca(m):
        ty = m.group(3)
        if ',' in ty and not ty.strip().startswith(('<', '[', '{')):
            return m.group(0)
        return m.group(0) + '\n  store %s zeroinitializer, ptr %s' % (ty.strip(), m.group(2))
    t = re.sub(r'^(\s*)(%[\w.]+) = alloca ((?:<[^>]*>|\[[^\]]*\]|\{[^}]*\}|%"[^"]*"|[\w.%]+))(?:, align \d+)?$', alloca, t, flags=re.M)

    def phi(m):
        ty = m.group(1)
        return re.sub(r'\[ (?:undef|poison),', '[ %s,' % zero_of(ty), m.group(0))
    t = re.sub(r'= phi ' + ZTYPE + r' [^\n]*', phi, t)
    return t


def apply_constants(t, md, named, consts):
    fcs = named.get('air.function_constants', [])
    used = set()
    for ref in fcs:
        node = md.get(mref(ref))
        if not node:
            continue
        sym = msym(node[0]); idx = mint(node[3]) if len(node) > 3 else None
        if sym is None or idx is None:
            continue
        words = consts.get(idx)
        t = re.sub(r'(?:tail )?call i1 @air\.is_function_constant_defined\(ptr(?: [a-z]+)* @%s\)' % re.escape(sym), 'or i1 false, %s' % ('true' if words is not None else 'false'), t)
        m = re.search(r'^(@%s = [^\n]*?constant )(.+?) undef(.*)$' % re.escape(sym), t, flags=re.M)
        if not m:
            continue
        ty = m.group(2).strip()
        if words is None:
            val = 'zeroinitializer' if ty.startswith('<') else ('false' if ty == 'i1' else '0' if ty[0] == 'i' else '0.0')
        else:
            used.add(idx)
            if ty.startswith('<'):
                n, b = ty_parts(ty)
                ws = (words + [0] * 4)[:n]
                val = '<' + ', '.join('%s %d' % (b, w) if b.startswith('i') else '%s bitcast (i32 %d to float)' % (b, w) for w in ws) + '>'
            elif ty == 'i1':
                val = 'true' if words[0] & 1 else 'false'
            elif ty[0] == 'i':
                val = str(words[0])
            elif ty == 'float':
                val = 'bitcast (i32 %d to float)' % words[0]
            else:
                die('function constant of type %s not served' % ty)
        t = t[:m.start()] + m.group(1) + ty + ' ' + val + m.group(3) + t[m.end():]
    t = re.sub(r'^declare [^\n]*@air\.is_function_constant_defined[^\n]*\n', '', t, flags=re.M)
    unused = set(consts) - used
    if unused:
        print('diffref: warning: case constants %s match no air.fc_initializer in the module' % sorted(unused), file=sys.stderr)
    return t


# ------------------------------------------------------------------------------------------------------ the wrapper
class Gen:
    def __init__(self):
        self.s = []
        self.n = 0
        self.strs = {}

    def tmp(self):
        self.n += 1
        return '%%t%d' % self.n

    def emit(self, x):
        self.s.append('  ' + x)

    def string(self, text):
        if text not in self.strs:
            self.strs[text] = '@str%d' % len(self.strs)
        return self.strs[text]


def build_wrapper(t, md, named, stage):
    mname = 'air.fragment' if stage == 'fragment' else 'air.vertex'
    ent = md[mref(named[mname][0])]
    fname = msym(ent[0])
    outs = md.get(mref(ent[1]), []) if mref(ent[1]) is not None else []
    ins = md.get(mref(ent[2]), []) if mref(ent[2]) is not None else []
    m = re.search(r'^define [^\n]*@%s\((.*)\) [^\n]*\{$' % re.escape(fname), t, flags=re.M)
    if not m:
        die('no definition of %s' % fname)
    mm = re.match(r'^define\s+(.*?)\s+@%s\(' % re.escape(fname), m.group(0))
    ret = first_type(mm.group(1).split(' ', 0)[0]) if False else None
    # the return type: everything between `define` and the name, after attributes
    rt_txt = mm.group(1)
    rm = re.search(r'(<\{.*\}>|\{.*\}|<\d+ x [a-z0-9]+>|[a-z][a-z0-9]*)$', rt_txt)
    ret = rm.group(1)
    ptypes = [first_type(a) for a in split_top(m.group(1))]
    g = Gen()
    argv = []
    argnodes = []
    for node in ins:
        nd = md.get(mref(node))
        argnodes.append(nd)
    if len(argnodes) != len(ptypes):
        die('%s has %d parameters and %d argument nodes' % (fname, len(ptypes), len(argnodes)))
    for i, (nd, pt) in enumerate(zip(argnodes, ptypes)):
        strs = [mstr(x) for x in nd]
        kind = next((s for s in strs if s in ('air.position', 'air.fragment_input', 'air.buffer', 'air.texture', 'air.sampler', 'air.render_target',
                                              'air.front_facing', 'air.vertex_id', 'air.instance_id', 'air.base_instance', 'air.base_vertex',
                                              'air.stage_in', 'air.sample_id')), None)
        if kind is None:
            die('argument %d of %s: kind not served (%s)' % (i, fname, [s for s in strs if s]))
        def after(key, k=1):
            j = next(j for j, s in enumerate(strs) if s == key)
            return nd[j + k]
        name = mstr(after('air.arg_name')) if 'air.arg_name' in strs else 'arg%d' % i
        n, b = ty_parts(pt)
        if kind == 'air.position':
            v = comps(g, n, b, lambda c: 'call float @rt_pos(ptr %%c, i32 %%x, i32 %%y, i32 %d)' % c)
        elif kind == 'air.fragment_input':
            sn = g.string(name)
            v = comps(g, n, b, lambda c, sn=sn: 'call float @rt_var(ptr %%c, ptr %s, i32 %%x, i32 %%y, i32 %d)' % (sn, c))
        elif kind == 'air.front_facing':
            t0 = g.tmp(); g.emit('%s = call i32 @rt_front(ptr %%c)' % t0); v = g.tmp(); g.emit('%s = icmp ne i32 %s, 0' % (v, t0))
        elif kind == 'air.buffer':
            loc = mint(after('air.location_index'))
            v = g.tmp(); g.emit('%s = call ptr @rt_buf(ptr %%c, i32 %d)' % (v, loc))
        elif kind == 'air.texture':
            loc = mint(after('air.location_index'))
            v = g.tmp(); g.emit('%s = call ptr @rt_tex(ptr %%c, i32 %d)' % (v, loc))
        elif kind == 'air.sampler':
            loc = mint(after('air.location_index'))
            v = g.tmp(); g.emit('%s = call ptr @rt_smp(ptr %%c, i32 %d)' % (v, loc))
        elif kind == 'air.render_target':
            ix = after('air.render_target')
            if mint(ix) is not None:
                idx = str(mint(ix))
            else:
                sym = msym(ix); idx = g.tmp(); g.emit('%s = load i32, ptr @%s' % (idx, sym))
            v = comps(g, n, b, lambda c, idx=idx: 'call float @rt_rtin(ptr %%c, i32 %s, i32 %%x, i32 %%y, i32 %d)' % (idx, c))
        elif kind in ('air.vertex_id', 'air.instance_id'):
            t0 = g.tmp()
            g.emit('%s = call i32 @%s' % (t0, 'rt_vid(ptr %c, i32 %x)' if kind == 'air.vertex_id' else 'rt_iid(ptr %c)'))
            v = t0
            if pt != 'i32':
                v = g.tmp(); g.emit('%s = trunc i32 %s to %s' % (v, t0, pt))
        elif kind in ('air.base_instance', 'air.base_vertex'):
            v = '0'
        else:
            die('argument kind %s not served' % kind)
        argv.append('%s %s' % (pt, v))
    # call
    g.emit('%%res = call %s @%s(%s)' % (ret, fname, ', '.join(argv)))
    # outputs
    elems = []   # (name, type, extractor)
    if ret.startswith('<{') or ret.startswith('{'):
        inner = split_top(ret[2:-2] if ret.startswith('<{') else ret[1:-1])
        for j, et in enumerate(inner):
            tt = g.tmp(); g.emit('%s = extractvalue %s %%res, %d' % (tt, ret, j)); elems.append((tt, et))
    else:
        elems.append(('%res', ret))
    outnodes = [x for x in outs]
    if len(outnodes) != len(elems):
        die('%s returns %d values and has %d output nodes' % (fname, len(elems), len(outnodes)))
    g.emit('%disc = call i32 @rt_take_discard()')
    g.emit('%isd = icmp ne i32 %disc, 0')
    g.emit('br i1 %isd, label %dis, label %nodis')
    body_out = []
    g2 = Gen(); g2.n = g.n + 1000; g2.strs = g.strs
    for (val, et), onode in zip(elems, outnodes):
        nd = md.get(mref(onode))
        strs = [mstr(x) for x in nd]
        if 'air.render_target' in strs:
            j = strs.index('air.render_target')
            ix = nd[j + 1]
            if mint(ix) is not None:
                oidx = str(mint(ix))
            else:
                oidx = g2.tmp(); g2.emit('%s = load i32, ptr @%s' % (oidx, msym(ix)))
            oname = None
        elif 'air.depth' in strs:
            oname = g2.string('depth')
        elif 'air.position' in strs:
            oname = g2.string('pos')
        elif 'air.vertex_output' in strs or 'air.fragment_output' in strs:
            oname = g2.string('v:' + (mstr(nd[next(j for j, s in enumerate(strs) if s and s.startswith('air.arg_name')) + 1]) if 'air.arg_name' in strs else 'out'))
        else:
            die('output kind not served: %s' % [s for s in strs if s])
        n, b = ty_parts(et)
        g2.emit('%%buf%d = alloca [4 x float]' % g2.n)
        buf = '%%buf%d' % g2.n; g2.n += 1
        for c in range(n):
            ev = val
            if n > 1:
                ev = g2.tmp(); g2.emit('%s = extractelement %s %s, i32 %d' % (ev, et, val, c))
            if b == 'half':
                f = g2.tmp(); g2.emit('%s = fpext half %s to float' % (f, ev)); ev = f
            elif b != 'float':
                die('output element type %s not served' % et)
            p = g2.tmp(); g2.emit('%s = getelementptr [4 x float], ptr %s, i32 0, i32 %d' % (p, buf, c))
            g2.emit('store float %s, ptr %s' % (ev, p))
        if oname is None:
            g2.emit('call void @rt_out_rt(i32 %%x, i32 %%y, i32 %s, i32 %d, i32 %d, ptr %s)' % (oidx, n, 1 if b == 'half' else 0, buf))
        else:
            g2.emit('call void @rt_out(i32 %%x, i32 %%y, ptr %s, i32 %d, i32 %d, ptr %s)' % (oname, n, 1 if b == 'half' else 0, buf))
    lines = ['define void @diff_lane(ptr %c, i32 %x, i32 %y, i32 %lane, ptr %user) {', 'entry:'] + g.s
    lines += ['nodis:'] + g2.s + ['  ret void', 'dis:', '  call void @rt_discard(i32 %x, i32 %y)', '  ret void', '}']
    # the first strings go through g2 too; emit all
    gl = ''.join('%s = private constant [%d x i8] c"%s\\00"\n' % (v, len(k) + 1, k) for k, v in g2.strs.items())
    init = ['define void @diff_init(ptr %c) {']
    ctors = [mm_.group(1) for mm_ in re.finditer(r'^define [^\n]*@(_GLOBAL__sub_I_[^\s(]+)\(\)', t, flags=re.M)]
    for c in ctors:
        init.append('  call void @%s()' % c)
    init += ['  ret void', '}']
    return '\n'.join(lines) + '\n' + '\n'.join(init) + '\n' + gl


def comps(g, n, b, call):
    """n components built from float calls, converted to element type b; returns the value name."""
    vals = []
    for c in range(n):
        f = g.tmp(); g.emit('%s = %s' % (f, call(c)))
        if b == 'half':
            h = g.tmp(); g.emit('%s = fptrunc float %s to half' % (h, f)); f = h
        elif b == 'float':
            pass
        elif b.startswith('i'):
            i = g.tmp(); g.emit('%s = bitcast float %s to i32' % (i, f)); f = i
            if b != 'i32':
                j = g.tmp(); g.emit('%s = trunc i32 %s to %s' % (j, f, b)); f = j
        vals.append(f)
    if n == 1:
        return vals[0]
    v = 'poison'
    for c, f in enumerate(vals):
        nv = g.tmp(); g.emit('%s = insertelement %s %s, %s %s, i32 %d' % (nv, vt(n, b), v, b, f, c)); v = nv
    return v


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('module'); ap.add_argument('case')
    ap.add_argument('-o', '--out', default=None); ap.add_argument('--keep', action='store_true')
    ap.add_argument('--build-only', action='store_true')
    a = ap.parse_args()
    out = a.out or os.path.join(OUT, 'ref-' + re.sub(r'\W', '_', os.path.basename(a.module)))
    os.makedirs(out, exist_ok=True)
    t = flatten(module_text(a.module))
    md, named = parse_md(t)
    stage = 'fragment' if 'air.fragment' in named else 'vertex' if 'air.vertex' in named else None
    if stage is None:
        die('no air.fragment or air.vertex entry point')
    t = zero_undef(t)
    t = apply_constants(t, md, named, case_consts(a.case))
    t, missing = rewrite_declares(t, None)
    # llvm.fmuladd -> a fused multiply-add (what the GPU does)
    t = re.sub(r'@llvm\.fmuladd\.', '@llvm.fma.', t)
    still = sorted(set(re.findall(r'^declare [^\n]*@(air\.[\w.]+)', t, flags=re.M)))
    if still:
        die('no definition for: ' + ', '.join(still) + '  (add to STUBS in diffref.py: stub())')
    wrapper = build_wrapper(t, md, named, stage)
    # remove the named air.* metadata that point at things the flat module has no use for? (kept: harmless)
    full = t + '\n' + RT_DECLS + '\n' + wrapper
    ll = os.path.join(out, 'ref.ll')
    open(ll, 'w').write(full)
    o = os.path.join(out, 'ref.o'); exe = os.path.join(out, 'ref')
    r = subprocess.run(['clang', '-O0', '-mf16c', '-mfma', '-Wno-override-module', '-c', '-x', 'ir', ll, '-o', o], capture_output=True, text=True)
    if r.returncode:
        die('clang: ' + r.stderr[:3000])
    r = subprocess.run(['g++', o, os.path.join(OUT, 'refmain.o'), os.path.join(OUT, 'rt.o'), '-o', exe, '-lm'], capture_output=True, text=True)
    if r.returncode:
        die('link: ' + r.stderr[:2000])
    if a.build_only:
        print(exe); return
    r = subprocess.run([exe, a.case], capture_output=True, text=True)
    sys.stdout.write(r.stdout)
    if r.returncode:
        sys.stderr.write(r.stderr)
        sys.exit(r.returncode)


if __name__ == '__main__':
    main()
