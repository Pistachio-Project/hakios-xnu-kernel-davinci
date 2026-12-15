# Differential harness: Apple's AIR on the CPU against our front end's NIR

For one AIR function (fragment or vertex) of a .air.bc / .metallib / .ll, a set of function-constant values and synthetic
inputs, compute the outputs of every pixel (vertex) two ways and compare:

* **A, reference** (`diffref.py`): Apple's specialised AIR run by LLVM on this CPU. The module is printed as LLVM text by our
  reader (air2nir --ll), flattened (no address spaces), the case's function constants are written into its
  `air.fc_initializer` globals and its own `air.static_init` constructor is run (that is Apple's specialiser's result), every
  `air.*` declaration is DEFINED in IR with Metal's semantics (`stub()`; one that has no definition is an error naming it), a
  wrapper `diff_lane` builds the entry point's arguments from the case by its argument metadata, and clang -O0 compiles it.
  undef/poison and allocas read as zero (our side's undef is zero too).
* **B, ours** (`diffnir`): `air_to_nir` (the same call the driver makes, same function-constant values, same compiler options),
  then an interpreter over the NIR (`nir_eval_const_opcode` for ALU; control flow, phis, variables, ubo/ssbo/scratch,
  framebuffer fetch `load_output`, tex/txl/txb/txd/txf/txs, ddx/ddy, discard). `--opt` first runs Mesa's generic NIR
  optimisation loop (the part of ir3_finalize_nir that is not ir3-specific). The ir3-specific lowering and the Adreno backend are
  NOT in this test.
* Shared by both (`rt.cpp`): the case file, the four lanes of a quad run as coroutines (so dfdx/dfdy/fwidth and implicit-lod
  sampling see their neighbours; fine derivatives, or coarse with `coarse 1`), the texture sampler (nearest/linear, address
  modes, mip filter, lod from the quad's coordinates) and the output lines. So texture FILTERING is not under test (what is
  tested is every argument the shader hands the sampler, and the sampler state our front end decodes: ours uses the
  front end's decoded `air_sampler_state`, the reference decodes the 64-bit word itself).

Why not llvmpipe/lavapipe: the host Mesa here is 25.0.7 built without gallivm (LLVM 23 is newer than that Mesa supports);
an interpreter of exactly the NIR the front end emits is smaller and shows the value of every pixel.

## Build and run

    tools/diff/build.sh [OUT]            # needs the host Mesa (plugin/tools/mk-mesa-host.sh); OUT default ./out
    export DIFF_OUT=OUT
    tools/diff/run.sh MODULE [CASE] [--state W0,W1,W2,W3] [--const IDX=W0[,..]] [--grid 8,8] [--seed N]
                     [--buf-range LO,HI] [--set FIELD=V[,V..]] [--opt] [--strict] [--show N]
    tools/diff/run.sh --self-test
    tools/diff/chain-sweep.py CHAIN_DIR [--seeds N] [--grid 8,8] [--opt]     # RenderBox's glyph chain at every state STATE.md lists

Without CASE a case is made from the module's metadata: varyings affine over the grid (flat for `air.flat`/integers), buffers
filled by their `air.struct_type_info` (halves, floats, ints, bools by field type; `--set NAME=V` pins a field),
8x8 textures (rand, 4 mips), samplers, `[[color(n)]]` reads, for a vertex function `vids 0..5`. The case is a text file
(rt.hpp / rt.cpp: loadCase) and is kept as OUT/case-*.txt; `DIFF_KEEP=1` keeps the generated reference program (OUT/tmp/ref-*/ref.ll).
Output lines are `OUT x y NAME N h|f HEX..` (rt0, rt1, depth, pos, v:NAME); discarded pixels print `DISCARD x y`.

Tolerance: half outputs 2^-8 relative / 2^-12 absolute, float 1e-4 / 1e-5, `--strict` tighter. The sides round the
operations of a half chain (mix, fma, pow) in different orders, so a few half ulps are not a finding.
Exit 0 agree, 1 differ, 2 a harness failure (the message says which side and why).

## What the self-test proves

Positive controls (both sides agree on 43 runs): celosia::fragmentShader (derivatives, six textures, half math) and
celosia::vertexShader, 14 kernels of plugin/tools/kernels (fwidth, textures, framebuffer fetch, MRT, depth, function constants,
flat/half varyings), and all 11 glyph-chain modules at representative states. Negative controls (8): one input changed on OUR
side only (coarse instead of fine derivatives, another texture, another varying, another buffer, another framebuffer colour,
another `_shader_state`) must each produce a DIFF. All eight do.
