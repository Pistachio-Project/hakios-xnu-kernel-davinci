"""diff.py --self-test: the harness on shaders known to be right (positive controls: both sides must agree), and the
same shaders with ONE input changed on our side only (negative controls: the comparison must see it)."""
import argparse, copy, os, sys

CELOSIA = os.environ.get('CELOSIA_DIR', os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', '..', '..', 'davinci-data/work/celosia'))
CHAIN = os.environ.get('CHAIN_DIR', os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', '..', '..', 'davinci-data/work/heroclock/chain'))
KERNELS = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), 'plugin/tools/kernels')

# (label, module, extra args, seeds)
POSITIVE = [
    ('celosia::fragmentShader', CELOSIA + '/f.air', [], [1, 2, 3, 4]),
    ('celosia::vertexShader', CELOSIA + '/v.air', [], [1, 2]),
] + [('kernel ' + k, KERNELS + '/' + k + '.ll', [], [1]) for k in
     ('tri_color_fs', 'tri_flat_fs', 'tri_fw_fs', 'tri_half_fs', 'tri_tex_fs', 'tri_fb_fs', 'tri_mrt_fs', 'dual_fs', 'depth_fs', 'tri_hc_fs', 'tri_pvt_fs',
      'tri_dbuf_fs', 'tri_cflat_fs', 'tri_color_vs', 'tri_flat_vs')] + [
    ('chain ' + f, CHAIN + '/' + f + '.air.bc', ['--state', st], [1, 2]) for f, st in (
        ('plane_color_fragment', '0x2,0,0x226,0x4'), ('path_distance_fragment', '0x1a,0xf0000,0x226,0x4'), ('path_interior_fragment', '0x18,0xb0000,0x226,0x4'),
        ('accumulator_color_fragment', '0x12,0x20000,0x226,0x44'), ('filter_blur_fragment', '0x803c001e,0,0x226,0x4'),
        ('filter_distance_fragment', '0x2001f,0,0x226,0x4'), ('primitive_image_fragment', '0x7,0,0x226,0x14'),
        ('plane__vertex', '0x2,0,0x226,0x4'), ('path_distance_vertex', '0x1a,0xf0000,0x226,0x4'), ('path_interior_vertex', '0x18,0xb0000,0x226,0x4'),
        ('primitive_image_vertex', '0x7,0,0x226,0x14'))]

# (label, module, args, edit of OUR case only, why the two must then differ)
NEGATIVE = [
    ('celosia: coarse derivatives on our side only', CELOSIA + '/f.air', [], ['^(zw .*)$=>\\1\ncoarse 1'], 'fine and coarse dfdx/dfdy differ across a quad'),
    ('celosia: another noise texture on our side', CELOSIA + '/f.air', [], ['^(texture 5 8 8 rgba16f rand )(\\d+)=>\\g<1>999'], 'the sampled texels differ'),
    ('celosia: another varying on our side', CELOSIA + '/f.air', [], ['^var uvMap affine -?[\\d.]+=>var uvMap affine 0.5'], 'the sample position differs'),
    ('celosia vertex: another buffer on our side', CELOSIA + '/v.air', [], ['^(buffer 3 )([0-9a-f]{8})=>\\g<1>00000000'], 'a uniform differs'),
    ('kernel tri_fw_fs: coarse on our side', KERNELS + '/tri_fw_fs.ll', [], ['^(zw .*)$=>\\1\ncoarse 1'], 'fwidth differs'),
    ('kernel tri_fb_fs: another framebuffer on our side', KERNELS + '/tri_fb_fs.ll', [], ['^rt 0 affine [-\\d.]+=>rt 0 affine 0.9'], 'the fetched colour differs'),
    ('chain filter_blur: another _shader_state (blur mode 9 against 1) on our side', CHAIN + '/filter_blur_fragment.air.bc', ['--state', '0x3c9001e,0,0x226,0x64'],
     ['^const 0 .*$=>const 0 0x3c1001e 0 0x226 0x4'], 'a different specialisation draws different pixels'),
    ('chain accumulator_color: another blend word (w3 0x65 against 0x44) on our side', CHAIN + '/accumulator_color_fragment.air.bc', ['--state', '0x12,0x24000,0x226,0x44'],
     ['^const 0 .*$=>const 0 0x12 0x24000 0x226 0x65'], 'a different specialisation draws different pixels'),
]


def main(a, run):
    os.makedirs(os.path.dirname(os.path.abspath(__file__)), exist_ok=True)
    ok = bad = 0
    print('== positive controls: the two sides must agree')
    for label, mod, extra, seeds in POSITIVE:
        for sd in seeds:
            b = copy.copy(a)
            b.seed, b.module, b.case_path, b.quiet = sd, mod, None, False
            b.state = None; b.const = []; b.ours_edit = []; b.show = 6
            if extra[:1] == ['--state']:
                b.state = extra[1]
            rc = run(b, mod, label='%s seed %d' % (label, sd))
            ok += rc == 0; bad += rc != 0
    print('== negative controls: one input changed on our side only, the comparison must see it')
    seen = 0
    for label, mod, extra, edits, why in NEGATIVE:
        b = copy.copy(a)
        b.seed, b.module, b.case_path, b.quiet = 1, mod, None, True
        b.state = extra[1] if extra[:1] == ['--state'] else None
        b.const = []; b.ours_edit = edits; b.show = 3
        rc = run(b, mod, label=label)
        if rc == 1:
            seen += 1; print('   -> caught (%s)' % why)
        else:
            bad += 1; print('   -> NOT caught (rc %d): the harness is blind to this' % rc)
    print('\nself-test: %d positive runs agreed, %d negative controls caught of %d, %d failures' % (ok, seen, len(NEGATIVE), bad))
    return 0 if bad == 0 else 1
