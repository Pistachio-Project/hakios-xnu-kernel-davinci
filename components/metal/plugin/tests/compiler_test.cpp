// The compiler inside the driver against the compiler outside it: each tools/kernels/*.ll compiled here must be, field
// for field and word for word, the fixture tools/mesa/ir3-dump.patch had Mesa's ir3_compiler write (tests/fixtures/
// *_air.hpp) -- the texture fields included, which hold the core's walk of the NIR (src/compiler.cpp) to the patch's.
// Without Mesa's libraries in the build (no MESA_BUILD) the compiler is a refusal, and that is checked instead.
#include <array>
#include <atomic>
#include <thread>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <ctime>
#include <sys/wait.h>
#include <tuple>
#include <unistd.h>
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "hakios-metal/compiler.hpp"
#include "hakios-metal/command.hpp"
#include "hakios-metal/compute.hpp"
#include "hakios-metal/fake_gpu.hpp"
#include "hakios-metal/gpu.hpp"
#include "fixtures/argbuf_res_air.hpp"
#include "hakios-metal/hakios_metal.h"
#include "fixtures/fill_id_air.hpp"
#include "fixtures/tex_copy_air.hpp"
#include "fixtures/tex_fill_air.hpp"
#include "fixtures/tex_size_h_air.hpp"
#include "fixtures/tg_arg_air.hpp"
#include "fixtures/ptr_phi_air.hpp"
#include "fixtures/tex_sample_gid_air.hpp"
#include "fixtures/tex_fill_h_air.hpp"
#include "fixtures/tri_dbuf_fs_bc.hpp"
#include "fixtures/tri_dwrite_fs_bc.hpp"
#include "fixtures/tri_color_fs_air.hpp"
#include "fixtures/tri_color_vs_air.hpp"
#include "fixtures/tri_flat_fs_air.hpp"
#include "fixtures/tri_cflat_fs_air.hpp"
#include "fixtures/tri_tex_fs_air.hpp"
#include "fixtures/tri_null_fs_air.hpp"
#include "fixtures/tri_mrt_fs_air.hpp"
#include "fixtures/tri_fb_fs_air.hpp"
#include "fixtures/tri_upos_vs_air.hpp"
#include "fixtures/tri_dpos_vs_air.hpp"
#include "fixtures/tri_flat_vs_air.hpp"
#include "hakios-metal/a6xx.hpp"
#include "test.hpp"

using namespace hakios::metal;

namespace {
// the bitcode llvm-as made of tools/kernels/NAME.ll (tools/kernels.mk: out/host/kernels/NAME.bc), when it is there
std::vector<uint8_t> bitcodeOf(const char* name) {
    std::vector<uint8_t> bytes;
    std::string path = std::string("out/host/kernels/") + name + ".bc";
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) return bytes;
    uint8_t buffer[4096];
    size_t n;
    while ((n = fread(buffer, 1, sizeof buffer, f)) > 0) bytes.insert(bytes.end(), buffer, buffer + n);
    fclose(f);
    return bytes;
}

// every field of a Kernel A compiled here against its fixture B, the words included (NAME for the messages)
void compareKernelFields(const char* name, const Kernel& a, const Kernel& b, bool fragment = false) {
    CHECK_EQ(a.numWords, b.numWords);
    CHECK(memcmp(a.words, b.words, 4 * std::min(a.numWords, b.numWords)) == 0);
    CHECK_EQ(a.instrlen, b.instrlen);
    CHECK_EQ(a.constlen, b.constlen);
    CHECK_EQ(a.maxReg, b.maxReg);
    CHECK_EQ(a.maxHalfReg, b.maxHalfReg);
    // (ir3_compiler builds its variant with the options zeroed, IR3_SINGLE_ONLY; a fragment stage here may take waves of
    // 128, and these few registers fit twice)
    CHECK_EQ(a.doubleThreadsize, fragment ? true : b.doubleThreadsize);
    CHECK_EQ(a.mergedRegs, b.mergedRegs);
    CHECK_EQ(a.earlyPreamble, b.earlyPreamble);
    CHECK_EQ(a.branchstackHw, b.branchstackHw);
    CHECK_EQ(a.sharedSize, b.sharedSize);
    CHECK_EQ(a.pvtmemSize, b.pvtmemSize);
    CHECK_EQ(a.pvtmemPerWave, b.pvtmemPerWave);
    for (int i = 0; i < 3; i++) CHECK_EQ(a.localSize[i], b.localSize[i]);
    CHECK_EQ(a.localSizeVariable, b.localSizeVariable);
    CHECK_EQ(a.localIdRegid, b.localIdRegid);
    CHECK_EQ(a.workGroupIdRegid, b.workGroupIdRegid);
    CHECK_EQ(a.numImmediates, b.numImmediates);
    CHECK(memcmp(a.immediates, b.immediates, 4 * std::min(a.numImmediates, b.numImmediates)) == 0);
    CHECK_EQ(a.immediatesOffsetVec4, b.immediatesOffsetVec4);
    CHECK_EQ(a.driverParamsOffsetVec4, b.driverParamsOffsetVec4);
    CHECK_EQ(a.numUbos, b.numUbos);
    CHECK_EQ(a.numSsbos, b.numSsbos);
    CHECK_EQ(a.numIbos, b.numIbos);
    CHECK_EQ(a.numSamp, b.numSamp);
    CHECK_EQ(a.numUboRanges, b.numUboRanges);
    for (uint32_t i = 0; i < a.numUboRanges && i < b.numUboRanges; i++) {
        CHECK_EQ(a.uboRanges[i].block, b.uboRanges[i].block);
        CHECK_EQ(a.uboRanges[i].offsetVec4, b.uboRanges[i].offsetVec4);
        CHECK_EQ(a.uboRanges[i].startDword, b.uboRanges[i].startDword);
        CHECK_EQ(a.uboRanges[i].sizeDwords, b.uboRanges[i].sizeDwords);
    }
    CHECK_EQ(a.constantDataOffset, b.constantDataOffset);
    CHECK_EQ(a.constantDataSize, b.constantDataSize);
    CHECK_EQ(a.constantDataUbo, b.constantDataUbo);
    // the texture fields: the compiler's walk of the NIR against the fixture writer's, slot by slot
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
        const KernelTexture& x = a.textures[i];
        const KernelTexture& y = b.textures[i];
        bool same = x.kind == y.kind && x.dim == y.dim && x.isArray == y.isArray && x.element == y.element && x.bits == y.bits &&
                    x.read == y.read && x.write == y.write && x.isNull == y.isNull;
        CHECK(same);
        if (!same) {
            std::fprintf(stderr, "  %s: texture slot %u compiled {%u, %u, %u, %u, %u, %u, %u, %u}, fixture {%u, %u, %u, %u, %u, %u, %u, %u}\n", name, i,
                         x.kind, x.dim, x.isArray, x.element, x.bits, x.read, x.write, x.isNull, y.kind, y.dim, y.isArray, y.element, y.bits, y.read,
                         y.write, y.isNull);
        }
    }
    CHECK_EQ(a.numTextureSlots, b.numTextureSlots);
    CHECK_EQ(a.samplerMask, b.samplerMask);
}

// NAME.ll compiled here against its fixture B: every field of the Kernel, the words, and what the compiler reported
// about the resources; NEEDLE is an instruction the listing must carry. Returns the compiled kernel for more checks.
std::unique_ptr<CompiledKernel> compareWithFixture(const char* name, const Kernel& b, const char* entry, const char* needle) {
    std::vector<uint8_t> bc = bitcodeOf(name);
    // a build with the compiler and no bitcode is a broken build, not a pass
    CHECK(!bc.empty());
    if (bc.empty()) {
        std::printf("       out/host/kernels/%s.bc is missing (make test MESA=1 assembles it)\n", name);
        return nullptr;
    }
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why);
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       %s: %s\n", name, why.c_str());
        return nullptr;
    }
    const Kernel& a = k->kernel;
    compareKernelFields(name, a, b);
    // the resources the front end reported (what was declared) against what the fixture says the code does with them:
    // a declared texture is the slot's sampled kind, a declared image its image kind, a declared sampler a bit of the mask
    for (const Resource& r : k->resources) {
        if (r.kind == Resource::kTexture || r.kind == Resource::kImage) {
            CHECK(r.index < kMaxTextureSlots);
            if (r.index >= kMaxTextureSlots) continue;
            const KernelTexture& t = b.textures[r.index];
            CHECK_EQ(t.kind, r.kind == Resource::kTexture ? kTexSampled : kTexImage);
            CHECK_EQ(r.textureDim, t.dim);
            CHECK_EQ(r.textureArray, t.isArray);
            CHECK_EQ(r.element, t.element);
            CHECK(!r.nullTexture);
            CHECK(!r.typeName.empty());
        } else if (r.kind == Resource::kSampler) {
            CHECK((b.samplerMask >> r.index) & 1);
            CHECK(!r.inlineSampler);
        }
    }
    CHECK(k->name == entry);
    CHECK(k->listing.find(needle) != std::string::npos);
    return k;
}
}  // namespace

TEST(compiler_without_mesa_refuses_by_name_and_with_it_matches_the_fixture) {
    std::vector<uint8_t> bc = bitcodeOf("fill_id");
    std::string why;
    if (!hasCompiler()) {
        auto k = compileAir(bc.data(), bc.size(), &why);
        CHECK(k == nullptr);
        CHECK(why.find("MESA_BUILD") != std::string::npos);
        std::printf("       (no compiler in this build: the fixture comparison did not run)\n");
        return;
    }
    compareWithFixture("fill_id", kernels::fill_id_air, "fill_id", "stib");
    // and a module that is not a kernel is refused by name, not compiled into something else
    uint8_t garbage[16] = {'B', 'C', 0xc0, 0xde, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(compileAir(garbage, sizeof garbage, &why) == nullptr);
    CHECK(why.find("refused") != std::string::npos);
}

// A size query is a tex too (txs), its result an integer whatever the texture holds: the texture's class comes from the
// sample, not from the query that follows it in tex_size_h -- else a half texture is called int and the kernel refused
// for a disagreement with its own declaration (mediaserverd's splitFg_rgba, which samples a texture and asks its size)
TEST(a_size_query_after_a_sample_leaves_the_texture_its_class) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the query typing did not run)\n");
        return;
    }
    auto k = compareWithFixture("tex_size_h", kernels::tex_size_h_air, "tex_size_h", "getsize");
    if (k) {
        CHECK_EQ(k->kernel.textures[0].element, uint8_t(kElemFloat));
        CHECK_EQ(k->kernel.textures[0].kind, uint8_t(kTexSampled));
    }
}

// A [[threadgroup(0)]] argument starts past the kernel's static threadgroup arrays: tg_arg's s[64] is 256 bytes from 0,
// so the argument is at 256 and the dispatch is given 256 + the encoder's length. At 0 (as it was) the two alias.
TEST(a_threadgroup_argument_starts_past_the_static_arrays) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the threadgroup layout did not run)\n");
        return;
    }
    auto k = compareWithFixture("tg_arg", kernels::tg_arg_air, "tg_arg", "l[r1.z+256]");
    if (k) {
        CHECK(k->hasThreadgroupArg);
        CHECK_EQ(k->threadgroupArgBase, 256u);
        CHECK_EQ(k->kernel.sharedSize, 256u);
    }
    // the twin: a kernel with no threadgroup argument says so, and keeps its base at 0
    auto fill = compareWithFixture("tex_fill", kernels::tex_fill_air, "tex_fill", "stib");
    if (fill) CHECK(!fill->hasThreadgroupArg);
}

// Pointer phis into one buffer at run-time offsets (a branch's two GEPs, a pointer stepped round a loop) translate:
// the front end carries the offset in a register; it refused both before (tools/air/chosencheck.sh holds the twins
// that are still refused: two buffers, and a loop whose back edge swaps the buffer)
TEST(a_pointer_phi_into_one_buffer_compiles) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the pointer phis did not run)\n");
        return;
    }
    auto k = compareWithFixture("ptr_phi", kernels::ptr_phi_air, "ptr_phi", "ldib");
    if (k) CHECK_EQ(k->kernel.numSsbos, 2u);
}

// The three texture kernels: the fixture writer's walk of the NIR (tools/mesa/ir3-dump.patch) and the core's
// (src/compiler.cpp) must name the same slots, dimensions, element classes, widths and samplers, or the dispatch
// would bind a kernel compiled on the phone otherwise than the one the fixture describes
TEST(compiler_matches_the_texture_fixtures) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the texture fixture comparison did not run)\n");
        return;
    }
    auto fill = compareWithFixture("tex_fill", kernels::tex_fill_air, "tex_fill", "stib.b.typed.2d.u32.4");
    if (fill) {
        // the image is the one resource with a texture kind; c is a constant buffer
        unsigned images = 0, textures = 0, samplers = 0;
        for (const Resource& r : fill->resources) {
            images += r.kind == Resource::kImage;
            textures += r.kind == Resource::kTexture;
            samplers += r.kind == Resource::kSampler;
        }
        CHECK_EQ(images, 1u);
        CHECK_EQ(textures, 0u);
        CHECK_EQ(samplers, 0u);
    }
    auto copy = compareWithFixture("tex_copy", kernels::tex_copy_air, "tex_copy", "isaml");
    if (copy) {
        bool inAt1 = false, outAt0 = false;
        for (const Resource& r : copy->resources) {
            inAt1 = inAt1 || (r.kind == Resource::kTexture && r.index == 1 && r.read && !r.write);
            outAt0 = outAt0 || (r.kind == Resource::kImage && r.index == 0 && r.write);
        }
        CHECK(inAt1);
        CHECK(outAt0);
        CHECK(copy->listing.find("t#1") != std::string::npos);
    }
    auto sample = compareWithFixture("tex_sample_gid", kernels::tex_sample_gid_air, "tex_sample_gid", "saml");
    if (sample) {
        bool samplerAt0 = false;
        for (const Resource& r : sample->resources) samplerAt0 = samplerAt0 || (r.kind == Resource::kSampler && r.index == 0);
        CHECK(samplerAt0);
        CHECK(sample->listing.find("s#0, t#0") != std::string::npos);
    }
    // the half image: the store typed by its VALUE (f16), the slot's class float as declared, 16-bit values
    auto half = compareWithFixture("tex_fill_h", kernels::tex_fill_h_air, "tex_fill_h", "stib.b.typed.2d.f16.4");
    if (half) {
        CHECK_EQ(half->kernel.textures[0].element, uint8_t(kElemFloat));
        CHECK_EQ(half->kernel.textures[0].bits, 16u);
        bool declared = false;
        for (const Resource& r : half->resources) declared = declared || (r.kind == Resource::kImage && r.typeName == "texture2d<half, write>");
        CHECK(declared);
    }
}

// What Apple declared and what the instructions do must name the same class: until 29 October the front end typed
// every texture write by the call's void return type, so a texture2d<half, write> stored u16 and the dispatch refused
// RGBA16Float for it. The compiler refuses such a kernel now, naming both; here the disagreement is made on purpose by
// rewriting the declaration in the module's own bytes (the type name is a plain string in the bitcode's string table).
TEST(compiler_refuses_a_declaration_that_disagrees_with_the_instructions) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("tex_fill_h");
    CHECK(!bc.empty());
    const std::string from = "texture2d<half, write>", to = "texture2d<uint, write>";
    auto it = std::search(bc.begin(), bc.end(), from.begin(), from.end());
    CHECK(it != bc.end());   // the declaration must be there as bytes, or this test checks nothing
    if (it == bc.end()) return;
    std::copy(to.begin(), to.end(), it);
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why);
    CHECK(k == nullptr);
    CHECK(why.find("declares texture 0 as texture2d<uint, write> but its instructions move float values") != std::string::npos);
    if (k != nullptr || why.find("declares texture 0") == std::string::npos) std::printf("       %s\n", why.c_str());
}

// --- the texture kernels a second way: the NIR walk's numbers as the listings predict them, with no fixture in between ---
namespace {
std::unique_ptr<CompiledKernel> compiled(const char* name) {
    std::vector<uint8_t> bc = bitcodeOf(name);
    CHECK(!bc.empty());
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why);
    if (k == nullptr) std::printf("       %s: %s\n", name, why.c_str());
    return k;
}

const Resource* resourceAt(const CompiledKernel& k, Resource::Kind kind, uint32_t index) {
    for (const Resource& r : k.resources) {
        if (r.kind == kind && r.index == index) return &r;
    }
    return nullptr;
}
}  // namespace

TEST(compiler_reads_the_image_only_kernel_off_the_nir) {
    if (!hasCompiler()) return;
    auto k = compiled("tex_fill");
    CHECK(k != nullptr);
    if (k == nullptr) return;
    const Kernel& a = k->kernel;
    CHECK(k->name == "tex_fill");
    CHECK_EQ(a.textures[0].kind, uint8_t(kTexImage));
    CHECK_EQ(a.textures[0].dim, uint8_t(kTexDim2D));
    CHECK_EQ(a.textures[0].isArray, 0u);
    CHECK_EQ(a.textures[0].element, uint8_t(kElemUint));
    CHECK_EQ(a.textures[0].bits, 32u);
    CHECK_EQ(a.textures[0].read, 0u);
    CHECK_EQ(a.textures[0].write, 1u);
    for (uint32_t i = 1; i < kMaxTextureSlots; i++) CHECK_EQ(a.textures[i].kind, uint8_t(kTexNone));
    CHECK_EQ(a.numTextureSlots, 0u);   // no sampled texture: no texture state at all, as Gallium builds none
    CHECK_EQ(a.samplerMask, 0u);
    CHECK_EQ(a.numSsbos, 0u);
    CHECK_EQ(a.numIbos, 1u);           // the image at IBO slot numSsbos + 0 = 0
    CHECK_EQ(a.numSamp, 1u);           // 0 textures + 1 image
    CHECK_EQ(a.numUbos, 0u);           // c is pushed
    CHECK_EQ(a.numUboRanges, 1u);
    CHECK(k->listing.find("stib.b.typed.2d.u32.4") != std::string::npos);
    // the resources carry the same shape, and Apple's declaration beside it
    const Resource* img = resourceAt(*k, Resource::kImage, 0);
    CHECK(img != nullptr);
    if (img != nullptr) {
        CHECK_EQ(img->textureDim, uint8_t(kTexDim2D));
        CHECK_EQ(img->textureArray, 0u);
        CHECK_EQ(img->element, uint8_t(kElemUint));
        CHECK(img->write && !img->read);
        CHECK(!img->nullTexture && !img->inlineSampler);
        CHECK(img->typeName == "texture2d<uint, write>");
    }
    CHECK(resourceAt(*k, Resource::kConstantBuffer, 0) != nullptr);
    CHECK_EQ(k->resources.size(), size_t(2));
}

TEST(compiler_reads_the_copy_kernel_off_the_nir) {
    if (!hasCompiler()) return;
    auto k = compiled("tex_copy");
    CHECK(k != nullptr);
    if (k == nullptr) return;
    const Kernel& a = k->kernel;
    // in [[texture(1)]] is sampled (isaml through the texture table), out [[texture(0)]] is an image (stib through IBO 0)
    CHECK_EQ(a.textures[1].kind, uint8_t(kTexSampled));
    CHECK_EQ(a.textures[1].dim, uint8_t(kTexDim2D));
    CHECK_EQ(a.textures[1].element, uint8_t(kElemUint));
    CHECK_EQ(a.textures[1].bits, 0u);
    CHECK_EQ(a.textures[1].read, 1u);
    CHECK_EQ(a.textures[1].write, 0u);
    CHECK_EQ(a.textures[0].kind, uint8_t(kTexImage));
    CHECK_EQ(a.textures[0].element, uint8_t(kElemUint));
    CHECK_EQ(a.textures[0].bits, 32u);
    CHECK_EQ(a.textures[0].write, 1u);
    CHECK_EQ(a.textures[0].read, 0u);
    CHECK_EQ(a.numTextureSlots, 2u);   // highest sampled index + 1: slot 0 of the texture table is a zero dummy
    CHECK_EQ(a.samplerMask, 0u);       // a txf names s#0 but reads no sampler: the dispatch still loads one zero TEX_SAMP
    CHECK_EQ(a.numSsbos, 0u);
    CHECK_EQ(a.numIbos, 1u);
    CHECK_EQ(a.numSamp, 3u);           // textures_used's last bit (2) + 1 image
    CHECK_EQ(a.numUbos, 0u);
    CHECK(k->listing.find("isaml") != std::string::npos);
    CHECK(k->listing.find("s#0, t#1") != std::string::npos);
    CHECK(k->listing.find("stib.b.typed.2d.u32.4.imm") != std::string::npos);
    const Resource* in = resourceAt(*k, Resource::kTexture, 1);
    const Resource* out = resourceAt(*k, Resource::kImage, 0);
    CHECK(in != nullptr && out != nullptr);
    if (in != nullptr && out != nullptr) {
        CHECK_EQ(in->textureDim, uint8_t(kTexDim2D));
        CHECK_EQ(in->element, uint8_t(kElemUint));
        CHECK(in->read && !in->write);
        CHECK(in->typeName == "texture2d<uint, read>");
        CHECK_EQ(out->textureDim, uint8_t(kTexDim2D));
        CHECK_EQ(out->element, uint8_t(kElemUint));
        CHECK(out->typeName == "texture2d<uint, write>");
    }
}

TEST(compiler_reads_the_sampling_kernel_off_the_nir) {
    if (!hasCompiler()) return;
    auto k = compiled("tex_sample_gid");
    CHECK(k != nullptr);
    if (k == nullptr) return;
    const Kernel& a = k->kernel;
    CHECK_EQ(a.textures[0].kind, uint8_t(kTexSampled));
    CHECK_EQ(a.textures[0].dim, uint8_t(kTexDim2D));
    CHECK_EQ(a.textures[0].isArray, 0u);
    CHECK_EQ(a.textures[0].element, uint8_t(kElemFloat));
    CHECK_EQ(a.textures[0].read, 1u);
    CHECK_EQ(a.textures[0].write, 0u);
    for (uint32_t i = 1; i < kMaxTextureSlots; i++) CHECK_EQ(a.textures[i].kind, uint8_t(kTexNone));
    CHECK_EQ(a.samplerMask, 1u);       // saml s#0
    CHECK_EQ(a.numTextureSlots, 1u);
    CHECK_EQ(a.numSsbos, 1u);          // out [[buffer(0)]]
    CHECK_EQ(a.numIbos, 1u);
    CHECK_EQ(a.numSamp, 1u);
    CHECK_EQ(a.numUbos, 0u);
    CHECK(k->listing.find("saml") != std::string::npos);
    CHECK(k->listing.find("s#0, t#0") != std::string::npos);
    const Resource* tex = resourceAt(*k, Resource::kTexture, 0);
    const Resource* samp = resourceAt(*k, Resource::kSampler, 0);
    const Resource* buf = resourceAt(*k, Resource::kDeviceBuffer, 0);
    CHECK(tex != nullptr && samp != nullptr && buf != nullptr);
    if (tex != nullptr && samp != nullptr) {
        CHECK_EQ(tex->textureDim, uint8_t(kTexDim2D));
        CHECK_EQ(tex->element, uint8_t(kElemFloat));
        CHECK(tex->typeName == "texture2d<float, sample>");
        CHECK(!samp->inlineSampler);
        CHECK(samp->typeName == "sampler");
        CHECK_EQ(samp->textureDim, uint8_t(kTexDimNone));
    }
    CHECK_EQ(k->resources.size(), size_t(3));
}

// --- the vertex and fragment stages ----------------------------------------------------------------------------------------
namespace {
// NAME.ll compiled here as a Stage against its fixture B (tools/mesa/ir3-dump.patch's emit_stage_fields): the Kernel part
// field for field as above, then every field of render.hpp's Stage. Returns the compiled stage, shared, for the link tests.
std::shared_ptr<CompiledStage> compareStageWithFixture(const char* name, const Stage& b, const char* entry, const char* needle) {
    std::vector<uint8_t> bc = bitcodeOf(name);
    CHECK(!bc.empty());
    if (bc.empty()) {
        std::printf("       out/host/kernels/%s.bc is missing (make test MESA=1 assembles it)\n", name);
        return nullptr;
    }
    std::string why;
    std::shared_ptr<CompiledStage> s = compileStage(bc.data(), bc.size(), &why);
    CHECK(s != nullptr);
    if (s == nullptr) {
        std::printf("       %s: %s\n", name, why.c_str());
        return nullptr;
    }
    const Stage& a = s->stage;
    compareKernelFields(name, a.k, b.k, b.kind == kStageFragment);
    CHECK_EQ(a.kind, b.kind);
    CHECK_EQ(a.numInputs, b.numInputs);
    for (uint32_t i = 0; i < kMaxStageInputs; i++) {
        const StageInput& x = a.inputs[i];
        const StageInput& y = b.inputs[i];
        bool same = x.slot == y.slot && x.regid == y.regid && x.compmask == y.compmask && x.inloc == y.inloc && x.sysval == y.sysval && x.bary == y.bary &&
                    x.flat == y.flat && x.half == y.half;
        CHECK(same);
        if (!same) {
            std::fprintf(stderr, "  %s: input %u compiled {%u, 0x%02x, 0x%x, %u, %u, %u, %u, %u}, fixture {%u, 0x%02x, 0x%x, %u, %u, %u, %u, %u}\n", name, i,
                         x.slot, x.regid, x.compmask, x.inloc, x.sysval, x.bary, x.flat, x.half, y.slot, y.regid, y.compmask, y.inloc, y.sysval, y.bary,
                         y.flat, y.half);
        }
    }
    CHECK_EQ(a.numOutputs, b.numOutputs);
    for (uint32_t i = 0; i < kMaxStageOutputs; i++) {
        const StageOutput& x = a.outputs[i];
        const StageOutput& y = b.outputs[i];
        bool same = x.slot == y.slot && x.regid == y.regid && x.half == y.half && x.pad == y.pad;
        CHECK(same);
        if (!same) {
            std::fprintf(stderr, "  %s: output %u compiled {%u, 0x%02x, %u, %u}, fixture {%u, 0x%02x, %u, %u}\n", name, i, x.slot, x.regid, x.half, x.pad,
                         y.slot, y.regid, y.half, y.pad);
        }
    }
    CHECK_EQ(a.numAttributes, b.numAttributes);
    CHECK_EQ(a.vertexIdRegid, b.vertexIdRegid);
    CHECK_EQ(a.instanceIdRegid, b.instanceIdRegid);
    CHECK_EQ(a.positionRegid, b.positionRegid);
    CHECK_EQ(a.pointSizeRegid, b.pointSizeRegid);
    CHECK_EQ(a.clipMask, b.clipMask);
    CHECK_EQ(a.cullMask, b.cullMask);
    CHECK_EQ(a.writesLayer, b.writesLayer);
    CHECK_EQ(a.writesViewport, b.writesViewport);
    CHECK_EQ(a.totalIn, b.totalIn);
    CHECK_EQ(a.fragCoordRegid, b.fragCoordRegid);
    CHECK_EQ(a.fragcoordCompmask, b.fragcoordCompmask);
    for (uint32_t i = 0; i < kIjCount; i++) CHECK_EQ(a.ijRegid[i], b.ijRegid[i]);
    CHECK_EQ(a.faceRegid, b.faceRegid);
    CHECK_EQ(a.sampleIdRegid, b.sampleIdRegid);
    CHECK_EQ(a.sampleMaskInRegid, b.sampleMaskInRegid);
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        CHECK_EQ(a.colorRegid[i], b.colorRegid[i]);
        CHECK_EQ(a.colorHalf[i], b.colorHalf[i]);
    }
    CHECK_EQ(a.numColorOutputs, b.numColorOutputs);
    CHECK_EQ(a.depthRegid, b.depthRegid);
    CHECK_EQ(a.sampleMaskRegid, b.sampleMaskRegid);
    CHECK_EQ(a.stencilRefRegid, b.stencilRefRegid);
    CHECK_EQ(a.writesPos, b.writesPos);
    CHECK_EQ(a.writesSmask, b.writesSmask);
    CHECK_EQ(a.writesStencilref, b.writesStencilref);
    CHECK_EQ(a.dualSrcBlend, b.dualSrcBlend);
    CHECK_EQ(a.hasKill, b.hasKill);
    CHECK_EQ(a.perSamp, b.perSamp);
    CHECK_EQ(a.readsPrimid, b.readsPrimid);
    CHECK_EQ(a.fbRead, b.fbRead);
    CHECK_EQ(a.needPixlod, b.needPixlod);
    CHECK_EQ(a.needFullQuad, b.needFullQuad);
    CHECK_EQ(a.numSamplerPrefetch, b.numSamplerPrefetch);
    for (uint32_t i = 0; i < kMaxSamplerPrefetch; i++) {
        const SamplerPrefetch& x = a.prefetch[i];
        const SamplerPrefetch& y = b.prefetch[i];
        bool same = x.src == y.src && x.sampId == y.sampId && x.texId == y.texId && x.dst == y.dst && x.wrmask == y.wrmask && x.half == y.half &&
                    x.cmd == y.cmd && x.bindless == y.bindless;
        CHECK(same);
        if (!same) {
            std::fprintf(stderr, "  %s: prefetch %u compiled {0x%02x, %u, %u, 0x%02x, 0x%x, %u, %u, %u}, fixture {0x%02x, %u, %u, 0x%02x, 0x%x, %u, %u, %u}\n", name, i,
                         x.src, x.sampId, x.texId, x.dst, x.wrmask, x.half, x.cmd, x.bindless, y.src, y.sampId, y.texId, y.dst, y.wrmask, y.half, y.cmd, y.bindless);
        }
    }
    CHECK_EQ(a.prefetchEndOfQuad, b.prefetchEndOfQuad);
    // the pads a fixture writes as zeros
    for (uint32_t i = 0; i < 3; i++) CHECK_EQ(a.pad0[i], 0u);
    for (uint32_t i = 0; i < 3; i++) CHECK_EQ(a.pad1[i], 0u);
    for (uint32_t i = 0; i < 2; i++) CHECK_EQ(a.pad2[i], 0u);
    for (uint32_t i = 0; i < 3; i++) CHECK_EQ(a.pad3[i], 0u);
    CHECK(s->name == entry);
    CHECK(s->listing.find(needle) != std::string::npos);
    if (s->listing.find(needle) == std::string::npos) std::printf("       %s: no \"%s\" in the listing\n", name, needle);
    return s;
}

// a copy of a compiled stage to mutate, its Kernel's pointers re-aimed at the copy's own vectors
std::shared_ptr<CompiledStage> copyOf(const std::shared_ptr<CompiledStage>& s) {
    auto c = std::make_shared<CompiledStage>(*s);
    c->stage.k.words = c->words.data();
    c->stage.k.immediates = c->immediates.empty() ? nullptr : c->immediates.data();
    c->stage.k.name = c->name.c_str();
    return c;
}

void expectRefusal(const std::string& got, const char* want) {
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  got      \"%s\"\n  expected \"%s\"\n", got.c_str(), want);
}

// the four stages compiled once for the tests below (each test re-checks it has them)
std::shared_ptr<CompiledStage>& stage(const char* name) {
    static std::shared_ptr<CompiledStage> flatVs, flatFs, colorVs, colorFs;
    if (!std::strcmp(name, "tri_flat_vs")) return flatVs;
    if (!std::strcmp(name, "tri_flat_fs")) return flatFs;
    if (!std::strcmp(name, "tri_color_vs")) return colorVs;
    return colorFs;
}

bool stagesCompiled() {
    bool all = true;
    for (const char* name : {"tri_flat_vs", "tri_flat_fs", "tri_color_vs", "tri_color_fs"}) {
        if (stage(name) == nullptr) {
            std::vector<uint8_t> bc = bitcodeOf(name);
            std::string why;
            if (!bc.empty()) stage(name) = compileStage(bc.data(), bc.size(), &why);
            if (stage(name) == nullptr) std::printf("       %s: %s\n", name, bc.empty() ? "no bitcode" : why.c_str());
        }
        all = all && stage(name) != nullptr;
    }
    CHECK(all);
    return all;
}
}  // namespace

// The four render stages compiled in-process against the fixtures the patched ir3_compiler wrote: the same words, the
// same tables, the same regids -- the fixture writer and compileStage run the same passes in the same order (turnip's)
TEST(compiler_matches_the_stage_fixtures) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the stage fixture comparison did not run)\n");
        return;
    }
    auto flatVs = compareStageWithFixture("tri_flat_vs", kernels::tri_flat_vs_air, "tri_flat_vs", "sel.b32");
    auto flatFs = compareStageWithFixture("tri_flat_fs", kernels::tri_flat_fs_air, "tri_flat_fs", "mov.u32u32 r0.x, 0x3e008081");
    auto colorVs = compareStageWithFixture("tri_color_vs", kernels::tri_color_vs_air, "tri_color_vs", "sel.b32");
    auto colorFs = compareStageWithFixture("tri_color_fs", kernels::tri_color_fs_air, "tri_color_fs", "bary.f");
    // the constant-buffer fragment stage: its pushed range compiled here as the fixture writer wrote it (block 0, 16 dwords at c0)
    auto cflatFs = compareStageWithFixture("tri_cflat_fs", kernels::tri_cflat_fs_air, "tri_cflat_fs", "mov.u32u32 r0.x, c0.x");
    if (cflatFs) {
        CHECK_EQ(cflatFs->stage.k.numUboRanges, 1u);
        CHECK_EQ(cflatFs->stage.k.uboRanges[0].block, 0u);
        CHECK_EQ(cflatFs->stage.k.uboRanges[0].sizeDwords, 16u);
        CHECK_EQ(cflatFs->stage.k.numUbos, 0u);
    }
    // the sampling fragment stage: one texture, one sampler, and the sample made a prefetch (into r0.z, all four
    // components, TEX_PREFETCH_SAM) -- the shape tri_tex_fs.ll was written to produce
    // a constexpr sampler: compiled into the stage's own sampler at the index the front end gave it (0, past the API's
    // none), its words those makeSampler gives Metal's repeat/repeat/clamp-to-edge, nearest, lod [0, 65504]
    {
        std::vector<uint8_t> bc = bitcodeOf("tri_ctex_fs");
        std::string why;
        auto s = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        CHECK(s != nullptr);
        if (s == nullptr) std::printf("       tri_ctex_fs: %s\n", why.c_str());
        if (s != nullptr) {
            CHECK_EQ(s->inlineSamplers.size(), size_t(1));
            SamplerDesc d;
            d.sAddress = 2;
            d.tAddress = 2;
            d.rAddress = 0;
            d.lodMaxClamp = 65504.0f;
            Sampler want;
            CHECK(makeSampler(d, &want, &why));
            if (!s->inlineSamplers.empty()) {
                CHECK_EQ(s->inlineSamplers[0].first, 0u);
                CHECK(memcmp(s->inlineSamplers[0].second.words, want.words, 16) == 0);
            }
            CHECK_EQ(s->stage.k.samplerMask, 1u);
            CHECK_EQ(s->stage.numSamplerPrefetch, 0u);   // a computed coordinate: an ordinary sam
        }
    }
    // seventeen constexpr samplers, sixteen of one state and one of another (RenderBox's uber_fragment: fifteen, six
    // distinct, past two API samplers): one index a distinct state, so two samplers, 0 and 1 -- one a global took the
    // seventeenth index, past the sixteen the table holds, and the stage was refused
    {
        std::vector<uint8_t> bc = bitcodeOf("tri_csamp17_fs");
        std::string why;
        auto s = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        CHECK(s != nullptr);
        if (s == nullptr) std::printf("       tri_csamp17_fs: %s\n", why.c_str());
        if (s != nullptr) {
            CHECK_EQ(s->inlineSamplers.size(), size_t(2));
            if (s->inlineSamplers.size() == 2) {
                CHECK_EQ(s->inlineSamplers[0].first, 0u);
                CHECK_EQ(s->inlineSamplers[1].first, 1u);
                CHECK(memcmp(s->inlineSamplers[0].second.words, s->inlineSamplers[1].second.words, 16) != 0);
            }
            CHECK_EQ(s->stage.k.samplerMask, 3u);
        }
    }
    // sincos with an out parameter (celosia::vertexShader of the iOS 27 hero wallpaper): air.fast_sincos.f32(x, ptr to an
    // alloca) returns the sine and stores the cosine; the pointer argument was read as a number and the stage refused
    {
        std::vector<uint8_t> bc = bitcodeOf("tri_sincos_vs");
        std::string why;
        auto s = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        CHECK(s != nullptr);
        if (s == nullptr) std::printf("       tri_sincos_vs: %s\n", why.c_str());
    }
    // vertex pulling from a device buffer: an ldib through IBO 0 of the 3D table
    auto dposVs = compareStageWithFixture("tri_dpos_vs", kernels::tri_dpos_vs_air, "tri_dpos_vs", "ldib");
    if (dposVs) {
        CHECK_EQ(dposVs->stage.k.numSsbos, 1u);
        CHECK_EQ(dposVs->stage.k.numIbos, 1u);
    }
    // vertex pulling from a constant buffer: an ldc through UBO 0, nothing pushed
    auto uposVs = compareStageWithFixture("tri_upos_vs", kernels::tri_upos_vs_air, "tri_upos_vs", "ldc");
    if (uposVs) {
        CHECK_EQ(uposVs->stage.k.numUbos, 1u);
        CHECK_EQ(uposVs->stage.k.numUboRanges, 0u);
    }
    auto texFs = compareStageWithFixture("tri_tex_fs", kernels::tri_tex_fs_air, "tri_tex_fs", "bary.f");
    if (texFs) {
        CHECK_EQ(texFs->stage.k.numTextureSlots, 1u);
        CHECK_EQ(texFs->stage.k.samplerMask, 1u);
        CHECK_EQ(texFs->stage.numSamplerPrefetch, 1u);
        CHECK_EQ(texFs->stage.prefetch[0].dst, 0x02u);
        CHECK_EQ(texFs->stage.prefetch[0].wrmask, 0xfu);
        CHECK_EQ(texFs->stage.prefetch[0].cmd, 1u);
        CHECK_EQ(texFs->stage.colorRegid[0], 0x02u);   // the colour output IS the prefetch's destination
    }
    // the null texture's slot: the 2D sample a prefetch, the 3D one a sam.3d, both through slot 0, which is marked
    auto nullFs = compareStageWithFixture("tri_null_fs", kernels::tri_null_fs_air, "tri_null_fs", "sam.3d");
    if (nullFs) {
        CHECK_EQ(nullFs->stage.k.numTextureSlots, 1u);
        CHECK_EQ(uint32_t(nullFs->stage.k.textures[0].isNull), 1u);
        CHECK_EQ(nullFs->stage.numSamplerPrefetch, 1u);
    }
    // two colour targets: [[color(0)]] in r0, [[color(1)]] in r1, and the pipeline links (MRT is the draw's to serve now)
    auto mrtFs = compareStageWithFixture("tri_mrt_fs", kernels::tri_mrt_fs_air, "tri_mrt_fs", "mov.u32u32 r1.w, 0x3f400000");
    if (mrtFs) {
        CHECK_EQ(mrtFs->stage.numColorOutputs, 2u);
        CHECK_EQ(mrtFs->stage.colorRegid[1], 0x04u);
        if (flatVs) {
            std::string why;
            auto linked = linkProgram(flatVs, mrtFs, PixelFormat::kRGBA8Unorm, &why);
            CHECK(linked != nullptr);
            if (linked == nullptr) std::printf("       %s\n", why.c_str());
            if (linked) CHECK_EQ(linked->program.link.mrtComponents, 0xffu);
        }
    }
    // a framebuffer fetch: lowerFbRead's texel fetch (isaml) of slot 0, marked as colour attachment 0's, the layer and
    // the sample folded to 0, so no VARYING_SLOT_LAYER input and no sample id are left for the draw to refuse
    auto fbFs = compareStageWithFixture("tri_fb_fs", kernels::tri_fb_fs_air, "tri_fb_fs", "isaml (f32)(xyz)");
    if (fbFs) {
        CHECK_EQ(uint32_t(fbFs->stage.fbRead), 1u);
        CHECK_EQ(uint32_t(fbFs->stage.k.textures[0].fbTarget), 1u);
        CHECK_EQ(fbFs->stage.k.numSamp, 1u);
        CHECK_EQ(fbFs->stage.sampleIdRegid, uint32_t(a6xx::kRegidNone));
        bool layer = false;
        for (uint32_t i = 0; i < fbFs->stage.numInputs; i++) layer |= fbFs->stage.inputs[i].slot == 22;   // VARYING_SLOT_LAYER
        CHECK(!layer);
    }
    // a framebuffer fetch beside the front end's null texture (CoreAnimation's fixed_frag_lph_cpf): the null slot sits
    // high in the table, and the fetch takes the lowest free slot, not one past the highest -- which ran past 16
    {
        std::vector<uint8_t> bc = bitcodeOf("tri_nullfb_fs");
        std::string why;
        std::shared_ptr<CompiledStage> s = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        CHECK(s != nullptr);
        if (s == nullptr) std::printf("       tri_nullfb_fs: %s\n", why.c_str());
        if (s) {
            int nullSlot = -1, fbSlot = -1;
            for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
                if (s->stage.k.textures[i].kind != kTexSampled) continue;
                if (s->stage.k.textures[i].isNull) nullSlot = int(i);
                if (s->stage.k.textures[i].fbTarget == 1) fbSlot = int(i);
            }
            CHECK(nullSlot >= 0 && fbSlot >= 0 && nullSlot != fbSlot);
            if (!(nullSlot >= 0 && fbSlot >= 0 && nullSlot != fbSlot)) std::printf("       null slot %d, framebuffer slot %d\n", nullSlot, fbSlot);
            CHECK(s->stage.k.numTextureSlots <= kMaxTextureSlots);
        }
    }
    // [[point_coord]]: lowered to a VARYING_SLOT_PNTC input (ir3 has no case for the system value and stops the process),
    // which the link feeds from the point sprite -- PS_REPL S at its first location, T at its second -- with no VS register
    {
        std::vector<uint8_t> bc = bitcodeOf("tri_pntc_fs");
        std::string why;
        std::shared_ptr<CompiledStage> s = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        CHECK(s != nullptr);
        if (s == nullptr) std::printf("       tri_pntc_fs: %s\n", why.c_str());
        if (s && flatVs) {
            int pntc = -1;
            for (uint32_t i = 0; i < s->stage.numInputs; i++) {
                if (s->stage.inputs[i].slot == 25 && s->stage.inputs[i].bary) pntc = int(i);
            }
            CHECK(pntc >= 0);
            auto linked = linkProgram(flatVs, s, PixelFormat::kRGBA8Unorm, &why);
            CHECK(linked != nullptr);
            if (linked == nullptr) std::printf("       %s\n", why.c_str());
            if (linked && pntc >= 0) {
                const uint32_t loc = s->stage.inputs[pntc].inloc;
                const uint32_t mode = linked->program.link.psReplMode[loc / 16] >> ((loc % 16) * 2);
                CHECK_EQ(mode & 0xfu, uint32_t(a6xx::PS_REPL_S | a6xx::PS_REPL_T << 2));
            }
        }
    }
    // a fragment stage's device buffers moved past the vertex stage's (compileStage's iboBase): compiled with base 1,
    // tri_dbuf_fs counts 2 SSBO slots and addresses the second; with base 0 one, and the first
    {
        std::vector<uint8_t> bc = bitcodeOf("tri_dbuf_fs");
        std::string why;
        auto plain = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        auto based = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why, {}, 1);
        CHECK(plain != nullptr && based != nullptr);
        if (plain == nullptr || based == nullptr) std::printf("       tri_dbuf_fs: %s\n", why.c_str());
        if (plain && based) {
            CHECK_EQ(plain->stage.k.numSsbos, 1u);
            CHECK_EQ(plain->iboBase, 0u);
            CHECK_EQ(based->stage.k.numSsbos, 2u);
            CHECK_EQ(based->iboBase, 1u);
            CHECK(plain->listing != based->listing);   // the IBO index in the load is not the same
        }
    }
    // a vertex stage that writes [[point_size]] links with it after the position, and linkProgram's check against
    // ir3_link_shaders (plus turnip's point size) agrees: CoreAnimation's fixed_vert_lph_gen + fixed_frag_lph_cpf was refused
    // by that check once the size was linked
    {
        std::vector<uint8_t> bc = bitcodeOf("tri_pt_vs");
        std::string why;
        std::shared_ptr<CompiledStage> pt = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        CHECK(pt != nullptr);
        if (pt != nullptr && flatFs != nullptr) {
            auto linked = linkProgram(pt, flatFs, PixelFormat::kRGBA8Unorm, &why);
            CHECK(linked != nullptr);
            if (linked == nullptr) std::printf("       %s\n", why.c_str());
            if (linked) CHECK(linked->program.link.psizeLoc != 0xffu);
        }
    }
    // AIR 2.3 writes no air.address_space on a buffer (MapKit's Clear::clear_vertex was refused at "a buffer in address
    // space 0"): the pointer's own address space says which kind it is. The constant one first, then its device twin,
    // which differs from it in the pointer alone -- a front end defaulting to either kind gets one of them wrong.
    for (const auto& [name, kind] : {std::pair<const char*, Resource::Kind>{"tri_oldcb_vs", Resource::kConstantBuffer}, {"tri_olddb_vs", Resource::kDeviceBuffer}}) {
        std::vector<uint8_t> bc = bitcodeOf(name);
        std::string why;
        std::shared_ptr<CompiledStage> old = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        CHECK(old != nullptr);
        if (old == nullptr) {
            std::printf("       %s: %s\n", name, why.c_str());
            continue;
        }
        CHECK_EQ(old->resources.size(), size_t(1));
        if (!old->resources.empty()) {
            CHECK_EQ(uint32_t(old->resources[0].kind), uint32_t(kind));
            CHECK_EQ(old->resources[0].index, 1u);
        }
        CHECK_EQ(old->stage.k.numSsbos != 0, kind == Resource::kDeviceBuffer);
    }
    stage("tri_flat_vs") = flatVs;
    stage("tri_flat_fs") = flatFs;
    stage("tri_color_vs") = colorVs;
    stage("tri_color_fs") = colorFs;
    // no buffer, texture or sampler in any of them: the first draw's shape
    for (const auto& s : {flatVs, flatFs, colorVs, colorFs}) {
        if (s == nullptr) continue;
        CHECK(s->resources.empty());
        CHECK_EQ(s->stage.k.numUboRanges, 0u);
        CHECK_EQ(s->stage.k.numSsbos, 0u);
        CHECK_EQ(s->stage.k.numUbos, 0u);
        CHECK_EQ(s->stage.k.numTextureSlots, 0u);
    }
    // the varyings' names: the VS side carries the mangled name the front end recorded, VAR0 first; the FS side is
    // left empty because air_shader_info only has air.arg_name ("color") for it, which cannot match the VS's string
    // (src/compiler.cpp says so; air-vs-fs.md's varying-names gap)
    if (colorVs != nullptr) {
        CHECK_EQ(colorVs->varyingNames.size(), size_t(1));
        if (!colorVs->varyingNames.empty()) CHECK(colorVs->varyingNames[0] == "generated(5colorDv4_f)");
    }
    if (flatVs != nullptr) CHECK(flatVs->varyingNames.empty());
    if (colorFs != nullptr) CHECK(colorFs->varyingNames.empty());
    if (flatFs != nullptr) CHECK(flatFs->varyingNames.empty());
}

// a kernel through compileStage and a stage through compileAir: each refused by name, not compiled into the other shape
TEST(compiler_refuses_a_kernel_as_a_stage_and_a_stage_as_a_kernel) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> kernel = bitcodeOf("fill_id"), vertex = bitcodeOf("tri_flat_vs"), fragment = bitcodeOf("tri_color_fs");
    CHECK(!kernel.empty() && !vertex.empty() && !fragment.empty());
    if (kernel.empty() || vertex.empty() || fragment.empty()) return;
    std::string why;
    CHECK(compileStage(kernel.data(), kernel.size(), &why) == nullptr);
    expectRefusal(why, "fill_id is a kernel: use compileAir");
    CHECK(compileAir(vertex.data(), vertex.size(), &why) == nullptr);
    expectRefusal(why, "tri_flat_vs is not a compute kernel; a vertex or fragment function goes through compileStage");
    CHECK(compileAir(fragment.data(), fragment.size(), &why) == nullptr);
    expectRefusal(why, "tri_color_fs is not a compute kernel; a vertex or fragment function goes through compileStage");
    // and a module that is not AIR at all
    uint8_t garbage[16] = {'B', 'C', 0xc0, 0xde, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(compileStage(garbage, sizeof garbage, &why) == nullptr);
    CHECK(why.find("the front end refused it") != std::string::npos);
}

// linkProgram over the four: the Linkage air-vs-fs.md worked by hand, held to Mesa's ir3_link_shaders inside
TEST(compiler_links_the_two_programs) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the link did not run)\n");
        return;
    }
    if (!stagesCompiled()) return;
    std::string why;
    auto flat = linkProgram(stage("tri_flat_vs"), stage("tri_flat_fs"), PixelFormat::kRGBA8Unorm, &why);
    CHECK(flat != nullptr);
    if (flat == nullptr) {
        std::printf("       tri_flat: %s\n", why.c_str());
    } else {
        const Linkage& l = flat->program.link;
        CHECK(flat->name == "tri_flat_vs+tri_flat_fs");
        CHECK(std::strcmp(flat->program.name, "tri_flat_vs+tri_flat_fs") == 0);
        CHECK_EQ(flat->program.vs.kind, uint8_t(kStageVertex));
        CHECK_EQ(flat->program.fs.kind, uint8_t(kStageFragment));
        CHECK_EQ(l.cnt, 1u);
        CHECK_EQ(l.maxLoc, 4u);
        CHECK_EQ(l.positionLoc, 0u);
        CHECK_EQ(l.var[0].slot, 0u);
        CHECK_EQ(l.var[0].regid, flat->program.vs.positionRegid);
        CHECK_EQ(l.var[0].compmask, 0xfu);
        CHECK_EQ(l.var[0].loc, 0u);
        for (uint32_t i = 0; i < 4; i++) CHECK_EQ(l.varmask[i], 0u);
        CHECK_EQ(l.mrtComponents, 0xfu);
        // the program's stages are the compiled ones, words and all
        CHECK(flat->program.vs.k.words == stage("tri_flat_vs")->words.data());
        CHECK(flat->vs == stage("tri_flat_vs") && flat->fs == stage("tri_flat_fs"));
    }
    auto color = linkProgram(stage("tri_color_vs"), stage("tri_color_fs"), PixelFormat::kRGBA8Unorm, &why);
    CHECK(color != nullptr);
    if (color == nullptr) {
        std::printf("       tri_color: %s\n", why.c_str());
    } else {
        const Linkage& l = color->program.link;
        CHECK_EQ(l.cnt, 2u);
        CHECK_EQ(l.maxLoc, 8u);
        CHECK_EQ(l.positionLoc, 4u);
        CHECK_EQ(l.var[0].slot, 32u);   // VAR0 at the FS's inloc 0, from the VS's colour register
        CHECK_EQ(l.var[0].regid, color->program.vs.outputs[1].regid);
        CHECK_EQ(l.var[0].compmask, 0xfu);
        CHECK_EQ(l.var[0].loc, 0u);
        CHECK_EQ(l.var[1].slot, 0u);    // the position after it
        CHECK_EQ(l.var[1].regid, color->program.vs.positionRegid);
        CHECK_EQ(l.var[1].compmask, 0xfu);
        CHECK_EQ(l.var[1].loc, 4u);
        CHECK_EQ(l.varmask[0], 0xfu);
        CHECK_EQ(l.varmask[1], 0u);
        for (uint32_t i = 0; i < 8; i++) CHECK_EQ(l.interpMode[i], 0u);
        for (uint32_t i = 0; i < 8; i++) CHECK_EQ(l.psReplMode[i], 0u);
        CHECK_EQ(l.mrtComponents, 0xfu);
    }
    // an unused varying is fine; a varying the VS does not write is not
    auto unused = linkProgram(stage("tri_color_vs"), stage("tri_flat_fs"), PixelFormat::kRGBA8Unorm, &why);
    CHECK(unused != nullptr);
    if (unused != nullptr) CHECK_EQ(unused->program.link.cnt, 1u);
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_color_fs"), PixelFormat::kRGBA8Unorm, &why) == nullptr);
    expectRefusal(why, "the fragment stage reads varying slot 32 (VAR0), which the vertex stage does not write");
    // the formats: a float4 into the float formats, not into the integer ones
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_flat_fs"), PixelFormat::kRGBA16Float, &why) != nullptr);
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_flat_fs"), PixelFormat::kRGBA32Float, &why) != nullptr);
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_flat_fs"), PixelFormat::kR32Uint, &why) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs returns floats into R32Uint, which holds integers");
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_flat_fs"), PixelFormat::kRGBA32Uint, &why) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs returns floats into RGBA32Uint, which holds integers");
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_flat_fs"), PixelFormat(999), &why) == nullptr);
    expectRefusal(why, "pixel format 999 is not served");
    // the stages the wrong way round
    CHECK(linkProgram(stage("tri_flat_fs"), stage("tri_flat_fs"), PixelFormat::kRGBA8Unorm, &why) == nullptr);
    expectRefusal(why, "tri_flat_fs is not a vertex stage");
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_flat_vs"), PixelFormat::kRGBA8Unorm, &why) == nullptr);
    expectRefusal(why, "tri_flat_vs is not a fragment stage");
    CHECK(linkProgram(nullptr, stage("tri_flat_fs"), PixelFormat::kRGBA8Unorm, &why) == nullptr);
    expectRefusal(why, "linkProgram needs a vertex and a fragment stage; one is missing");
}

// Each thing the first draw does not serve, made from a compiled stage by one change, and the sentence linkProgram
// refuses it with -- so that every refusal render.hpp names is known to be looked at
TEST(compiler_link_refuses_what_the_first_draw_does_not_serve) {
    if (!hasCompiler()) return;
    if (!stagesCompiled()) return;
    std::string why;
    const auto& vs = stage("tri_flat_vs");
    const auto& fs = stage("tri_flat_fs");
    auto link = [&](const std::shared_ptr<CompiledStage>& v, const std::shared_ptr<CompiledStage>& f, PixelFormat format = PixelFormat::kRGBA8Unorm) {
        return linkProgram(v, f, format, &why);
    };
    // the unchanged pair links: every refusal below is the one change
    CHECK(link(vs, fs) != nullptr);
    auto m = copyOf(vs);
    m->stage.numAttributes = 1;   // attributes link: the vertex descriptor is the draw's to judge
    CHECK(link(m, fs) != nullptr);
    m = copyOf(vs);
    m->stage.k.numSsbos = 1;   // a device buffer links: the draw loads the 3D IBO table (and refuses it unbound)
    CHECK(link(m, fs) != nullptr);
    m = copyOf(fs);
    m->stage.k.numUboRanges = 1;   // a pushed range links: the draw serves it (and refuses it there if nothing is bound)
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.k.numUbos = 1;   // an indexed constant buffer links: the draw loads its UBO descriptor (and refuses it unbound)
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.k.textures[3].kind = kTexSampled;   // a sampled texture links in a fragment stage: the draw binds it
    m->stage.k.numTextureSlots = 4;
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.k.textures[1].kind = kTexImage;   // an image links: the draw puts its storage descriptor in the 3D IBO table
    CHECK(link(vs, m) != nullptr);
    m = copyOf(vs);
    m->stage.k.textures[0].kind = kTexSampled;   // and in a vertex stage (SB6_VS_TEX); an image there is refused as in the FS
    m->stage.k.numTextureSlots = 1;
    m->stage.k.samplerMask = 1;
    CHECK(link(m, fs) != nullptr);
    m->stage.k.textures[0].kind = kTexImage;
    CHECK(link(m, fs) != nullptr);
    m = copyOf(fs);
    m->stage.numColorOutputs = 2;   // [[color(1)]] counted and not written: a gap, which links (the draw serves gaps)
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.numColorOutputs = 9;
    CHECK(link(vs, m) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs writes 9 colour output(s): 8 at most are served (the draw's rule)");
    m = copyOf(fs);
    m->stage.depthRegid = 0;   // a stage writing depth links: the draw gives its register to the depth test
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.stencilRefRegid = 4;
    CHECK(link(vs, m) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs writes a stencil reference: no stencil attachment is served");
    m = copyOf(fs);
    m->stage.sampleMaskRegid = 4;
    CHECK(link(vs, m) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs writes a sample mask: no multisampling is served");
    m = copyOf(fs);
    m->stage.fbRead = 1;   // a framebuffer fetch is the draw's to serve now (its slot is checked there): the pipeline links
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.perSamp = 1;
    CHECK(link(vs, m) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs runs per sample: no multisampling is served");
    m = copyOf(fs);
    m->stage.dualSrcBlend = 1;   // links: the draw takes the second colour as the blend's second source
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.readsPrimid = 1;
    CHECK(link(vs, m) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs reads the primitive id: not served");
    m = copyOf(fs);
    m->stage.numSamplerPrefetch = 1;   // a prefetch links: the draw writes its command (and judges its slots there)
    CHECK(link(vs, m) != nullptr);
    // the colour class the other way: an integer output (what a uint4 return reads as) into the float format, and into R32Uint
    m = copyOf(fs);
    m->stage.outputs[0].pad = kElemUint;
    CHECK(link(vs, m) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs returns integers into RGBA8Unorm, which holds floats");
    CHECK(link(vs, m, PixelFormat::kR32Uint) != nullptr);
    // the constant budget: 512 vec4 for the two stages together (ir3_compiler.c:185), the sum at the edge passes
    m = copyOf(vs);
    m->stage.k.constlen = 512 - fs->stage.k.constlen;
    CHECK(link(m, fs) != nullptr);
    m->stage.k.constlen = 512 - fs->stage.k.constlen + 4;
    CHECK(link(m, fs) == nullptr);
    expectRefusal(why, ("the two stages need 516 vec4 of constants together (" + std::to_string(512 - fs->stage.k.constlen + 4) + " + " +
                        std::to_string(fs->stage.k.constlen) + "): the pipeline has 512 (ir3_compiler.c max_const_pipeline)")
                           .c_str());
    // and what render::link refuses comes through with its own sentence
    m = copyOf(vs);
    m->stage.positionRegid = a6xx::kRegidNone;
    CHECK(link(m, fs) == nullptr);
    expectRefusal(why, "tri_flat_vs writes no position: nothing to rasterize");
}

// Metal's dfdx/dfdy/fwidth are per-pair (fine) derivatives on Apple's GPU: the lane in the quad's second row takes its own row's
// difference. NIR's plain ddx is the coarse one on Adreno (ir3 maps it to dsx, which gives every lane of the quad the top row's
// difference); RenderBox's filter_distance divides by |dfdx|+|dfdy| of a fetched value, so coarse made its edge softening wrong by
// the quad's other row. The stage must use the fine form (dsxpp/dsypp macros).
TEST(derivatives_are_fine_like_metals) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("tri_fw_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto s = compileStage(bc.data(), bc.size(), &why);
    CHECK(s != nullptr);
    if (s == nullptr) { std::printf("       tri_fw_fs: %s\n", why.c_str()); return; }
    CHECK(s->listing.find("dsxpp") != std::string::npos);
    CHECK(s->listing.find("dsypp") != std::string::npos);
    CHECK(s->listing.find("dsx ") == std::string::npos);
    CHECK(s->listing.find("dsy ") == std::string::npos);
    if (s->listing.find("dsxpp") == std::string::npos) std::printf("%s\n", s->listing.c_str());
}

// A float2 written to [[color(1)]] (RenderBox's path_interior / path_distance coverage: an RG32Float target blended ADD/MAX).
// RB_RENDER_COMPONENTS (link.cpp, as turnip's tu6_emit_fs_outputs) names all four components of a target the stage writes, so
// the RB reads the two registers after the shader's own pair: the stage must have written them (0, 1: Metal's default for
// the components a narrower output does not carry), or a blend factor that names the source alpha, or any later change to the
// write mask, reads whatever those registers held.
TEST(a_float2_colour_output_defines_the_components_it_does_not_carry) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("tri_rg1_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto s = compileStage(bc.data(), bc.size(), &why);
    CHECK(s != nullptr);
    if (s == nullptr) { std::printf("       tri_rg1_fs: %s\n", why.c_str()); return; }
    CHECK_EQ(s->stage.numColorOutputs, 2u);
    CHECK(s->stage.colorRegid[0] == a6xx::kRegidNone);
    CHECK(s->stage.colorRegid[1] != a6xx::kRegidNone);
    const uint32_t r = s->stage.colorRegid[1] >> 2;   // the vec4 register holding the target's four components (regid is r*4+comp)
    char z[32], w[32];
    std::snprintf(z, sizeof z, "r%u.z", r);
    std::snprintf(w, sizeof w, "r%u.w", r);
    const bool zdef = s->listing.find(std::string(z)) != std::string::npos, wdef = s->listing.find(std::string(w)) != std::string::npos;
    CHECK(zdef);
    CHECK(wdef);
    if (!zdef || !wdef) std::printf("%s\n", s->listing.c_str());
}

// The pipeline's function constants reach the module: tri_fc_fs's colour is four literals once they are folded, and
// each set of constants gives its own (the .ll's table). "Supplied as zero" and "not supplied" must differ -- the
// guarded constant's is_function_constant_defined says which -- and a constant the module does not declare is ignored.
TEST(compiler_specialises_a_stage_by_the_pipelines_function_constants) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("tri_fc_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    // the four mov immediates into r0.x..w, in the listing's own words
    auto colour = [&](const FunctionConstants& c, std::string* error) -> std::vector<std::string> {
        std::string why;
        auto s = compileStage(bc.data(), bc.size(), &why, c);
        if (s == nullptr) {
            *error = why;
            return {};
        }
        std::vector<std::string> out;
        for (const char* r : {"r0.x, ", "r0.y, ", "r0.z, ", "r0.w, "}) {
            size_t at = s->listing.find(std::string("mov.u32u32 ") + r);
            out.push_back(at == std::string::npos ? "?" : s->listing.substr(at + 11 + strlen(r), s->listing.find('\n', at) - at - 11 - strlen(r)));
        }
        return out;
    };
    struct Case {
        FunctionConstants constants;
        std::vector<std::string> want;
        const char* what;
    };
    const Case cases[] = {
        {{}, {"0", "0", "0x3e800000", "0x3e800000"}, "nothing supplied"},
        // (7 / 255 folded as 7 * (1 / 255), which is one ulp above the quotient, 0x3ce0e0e1: the store still makes it 7)
        {{{0, 7}, {1, 1}}, {"0x3ce0e0e2", "0x3f800000", "0x3e800000", "0x3f800000"}, "0 = 7, 1 = true"},
        {{{0, 0}}, {"0", "0x3f800000", "0x3e800000", "0x3e800000"}, "0 = 0"},
        {{{1, 1}, {9, 123}}, {"0", "0", "0x3e800000", "0x3f800000"}, "1 = true, and 9, which the module does not declare"},
    };
    for (const Case& c : cases) {
        std::string error;
        std::vector<std::string> got = colour(c.constants, &error);
        CHECK(error.empty());
        CHECK(got == c.want);
        if (got != c.want) {
            std::printf("       %s: %s", c.what, error.c_str());
            for (const auto& g : got) std::printf(" [%s]", g.c_str());
            std::printf("\n");
        }
    }
}

// A compute kernel's EXPLICIT imageblock is threadgroup scratch: the front end takes it, places its region past the static
// threadgroup arrays (none here: base 0, 8 bytes a thread) and the kernel carries the numbers the dispatch counts. The
// thread limit comes from the compiled variant. The twins -- an IMPLICIT imageblock (a tile shader's) and the two slice
// writes this front end cannot prove (a second i1 that is true, a lod that is not constant) -- are refused by name.
TEST(an_explicit_imageblock_kernel_compiles_and_its_twins_are_refused_by_name) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the imageblock kernels did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("imageblock_copy");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK_EQ(k->kernel.imageblockBytes, 8u);
    CHECK_EQ(k->kernel.imageblockBase, 0u);
    CHECK_EQ(k->kernel.sharedSize, 0u);
    CHECK(k->kernel.localSizeVariable);
    CHECK(k->kernel.maxThreads >= 64 && k->kernel.maxThreads <= 1024);
    CHECK(k->listing.find("stib") != std::string::npos);
    // the dispatch counts the region: 8x8 threads of 8 bytes, and the thread limit is the variant's
    const uint32_t local[3] = {8, 8, 1};
    CHECK_EQ(compute::sharedBytesOf(k->kernel, 0, local), (8u * 8u + 1u) * 8u);   // the spare element counts
    const struct { const char* name; const char* needle; } twins[] = {
        {"imageblock_implicit", "IMPLICIT imageblock input"},
        {"imageblock_flag", "second i1 operand not the constant false"},
        {"imageblock_lodpast", "to mip level 9; levels 0 to 5 are served"},
    };
    for (const auto& t : twins) {
        std::vector<uint8_t> tb = bitcodeOf(t.name);
        CHECK(!tb.empty());
        if (tb.empty()) continue;
        std::string tw;
        CHECK(compileAir(tb.data(), tb.size(), &tw, {}) == nullptr);
        CHECK(tw.find(t.needle) != std::string::npos);
        if (tw.find(t.needle) == std::string::npos) std::printf("       %s: %s\n", t.name, tw.c_str());
    }
}

// The imageblock's tile is the encoder's, and a compiled kernel finds it at run time: imageblock_copy (group 8x8) reads W and
// H out of the driver params' work_dim word, so it has driver params, and a dispatch with a block of 16x32 is served and
// counted as 16 * 32 elements, one with a block smaller than the group is refused by name, and a texture made ShaderRead alone
// is stored through (a linear texture takes the store whatever its usage says).
TEST(a_compiled_imageblock_kernel_is_dispatched_with_the_encoders_tile) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("imageblock_copy");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) return;
    CHECK(k->kernel.driverParamsOffsetVec4 >= 0);
    CHECK(k->listing.find("stl") != std::string::npos);
    CHECK_EQ(compute::sharedBytesOf(k->kernel, 0, std::array<uint32_t, 3>{8, 8, 1}.data(), 16, 32), (16u * 32u + 1u) * 8u);
    auto fake = std::make_unique<FakeGpu>();
    FakeGpu* f = fake.get();
    Gpu gpu(std::move(fake));
    auto queue = CommandQueue::make(gpu, &why);
    CHECK(queue != nullptr);
    if (queue == nullptr) return;
    TextureDesc td;
    td.format = PixelFormat::kRGBA16Float;
    td.width = td.height = 64;
    td.usage = kTextureUsageRead;   // never given write usage
    auto out = Texture::make(gpu, td, &why);
    CHECK(out != nullptr);
    if (out == nullptr) return;
    const uint32_t groups[3] = {4, 4, 1}, local[3] = {8, 8, 1};
    const auto run = [&](uint32_t w, uint32_t h, std::string* err) {
        Bindings b;
        b.textures = {out.get()};
        b.imageblockWidth = w;
        b.imageblockHeight = h;
        auto cb = queue->commandBuffer();
        const bool ok = cb->dispatch(k->kernel, groups, local, b);
        *err = cb->error();
        if (ok) {
            cb->commit();
            cb->waitUntilCompleted();
        }
        return ok;
    };
    std::string err;
    CHECK(run(0, 0, &err));            // never set: the group's own
    if (!err.empty()) std::printf("       %s\n", err.c_str());
    CHECK(run(16, 32, &err));          // larger than the group, the shape CoreAnimation sets
    if (!err.empty()) std::printf("       %s\n", err.c_str());
    CHECK_EQ(f->stats().faults, 0u);
    CHECK(!run(4, 8, &err));
    CHECK(err.find("imageblock_copy has an explicit imageblock of 4x8 elements and a threadgroup of 8x8") != std::string::npos);
    CHECK(run(16, 8, &err));          // covers 8x8 in both dimensions
    CHECK(!run(32, 4, &err));
    // a block too big for 32 KiB of 8-byte elements: 64 * 65 * 8 = 33280
    CHECK(!run(64, 65, &err));
    CHECK(err.find("(its explicit imageblock takes 0 + (64 * 65 + 1 spare) * 8)") != std::string::npos);
    // the spare element is in the 32 KiB: 64 * 64 * 8 is exactly 32768 and is refused with it (32776), 64 * 63 + 1 fits
    CHECK(!run(64, 64, &err));
    CHECK(err.find("with 32776 bytes of threadgroup memory (its explicit imageblock takes 0 + (64 * 64 + 1 spare) * 8)") != std::string::npos);
    CHECK(run(64, 63, &err));
}

// imageblock_wide: a 16x16 group over a 16x32 block, each thread writing its own element and the one 16 rows below, the slice
// 16x32. The block is what the slice and the second write are bounded by, not the group: with no imageblock set the block is
// 16x16 and the slice does not fit it (refused by name, saying the client never set one); 16x16 set is the same; 16x32 is served
// at 16 * 32 * 8 = 4096 bytes. (air_run, the pixel check through softpipe, is not built on this host -- only air2nir, libair and
// ir3_compiler are -- so the arithmetic is checked in the ir3 listing instead: the element address is (y * W + x) * 8 with W read
// from the driver params, and it is cut to the block's last element, an unsigned min.)
TEST(an_imageblock_taller_than_its_group_is_served_by_its_block_and_bounded_by_it) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("imageblock_wide");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK_EQ(k->kernel.imageblockSliceMax[0], 16u);
    CHECK_EQ(k->kernel.imageblockSliceMax[1], 32u);
    CHECK(k->kernel.driverParamsOffsetVec4 >= 0);
    CHECK_EQ(compute::sharedBytesOf(k->kernel, 0, std::array<uint32_t, 3>{16, 16, 1}.data(), 16, 32), k->kernel.imageblockBase + (16u * 32u + 1u) * 8u);
    // the listing: the stores and loads through shared memory (stl/ldl), an unsigned min bounding each element, and a shift
    // of 3 (the 8-byte element) after the multiply by the width
    CHECK(k->listing.find("stl") != std::string::npos && k->listing.find("ldl") != std::string::npos);
    CHECK(k->listing.find("min.u") != std::string::npos);
    auto fake = std::make_unique<FakeGpu>();
    FakeGpu* f = fake.get();
    Gpu gpu(std::move(fake));
    auto queue = CommandQueue::make(gpu, &why);
    CHECK(queue != nullptr);
    if (queue == nullptr) return;
    TextureDesc td;
    td.format = PixelFormat::kRGBA16Float;
    td.width = td.height = 64;
    td.usage = kTextureUsageRead | kTextureUsageWrite;
    auto out = Texture::make(gpu, td, &why);
    CHECK(out != nullptr);
    if (out == nullptr) return;
    const uint32_t groups[3] = {2, 2, 1}, local[3] = {16, 16, 1};
    const auto run = [&](uint32_t w, uint32_t h, std::string* err) {
        Bindings b;
        b.textures = {out.get()};
        b.imageblockWidth = w;
        b.imageblockHeight = h;
        auto cb = queue->commandBuffer();
        const bool ok = cb->dispatch(k->kernel, groups, local, b);
        *err = cb->error();
        if (ok) {
            cb->commit();
            cb->waitUntilCompleted();
        }
        return ok;
    };
    std::string err;
    CHECK(!run(0, 0, &err));
    CHECK(err.find("imageblock_wide copies a slice of 16x32 out of its explicit imageblock, which is 16x16 (the client never set an imageblock with setImageblockWidth:height:") != std::string::npos);
    CHECK(!run(16, 16, &err));
    CHECK(err.find("which is 16x16 (the encoder's): smaller than the slice") != std::string::npos);
    CHECK(run(16, 32, &err));
    if (!err.empty()) std::printf("       %s\n", err.c_str());
    CHECK(run(32, 32, &err));
    CHECK_EQ(f->stats().faults, 0u);
}

// An imageblock coordinate outside the encoder's W x H tile lands on the SPARE element (index W * H, the allocation's one more),
// not on a real one: imageblock_oob stores at (16, 0), (0, 32) and (-1, 0) of a 16x32 block, where the old clamp
// umin(y * W + x, W * H - 1) wrapped (16, 0) into element (0, 1) and put the other two on the last element. The selection is
// a compare of each coordinate against W and H (cmps.u.lt) and a select, not a min: no min.u is left in the listing (nothing else
// in this kernel takes one). The allocation counts the element; the numbers themselves were checked by evaluating the NIR
// (the offsets of the three stores with work_dim = 16 | 32 << 16: all 16 * 32 * 8 + base) in a scratch program.
TEST(an_imageblock_coordinate_outside_its_tile_lands_on_the_spare_element) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("imageblock_oob");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK(k->listing.find("cmps.u.lt") != std::string::npos);
    CHECK(k->listing.find("sel.b32") != std::string::npos);
    CHECK(k->listing.find("min.u") == std::string::npos);
    CHECK_EQ(k->kernel.imageblockBytes, 8u);
    CHECK_EQ(compute::sharedBytesOf(k->kernel, 0, std::array<uint32_t, 3>{16, 16, 1}.data(), 16, 32), k->kernel.imageblockBase + (16u * 32u + 1u) * 8u);
    // the allocation is (W * H + 1) elements for any block
    CHECK_EQ(compute::sharedBytesOf(k->kernel, 0, std::array<uint32_t, 3>{16, 16, 1}.data(), 64, 64), k->kernel.imageblockBase + 4097u * 8u);
}

// The entry zero pass (boot-arg metal_ib_zero, HAKIOS_METAL_IB_ZERO read at each compile): with it on, an explicit imageblock
// kernel's code starts with a loop of stores of zeros over W * H + 1 elements (a vec2 u32 store of the 8-byte element, stl.u32 ...
// 2) and a barrier before the kernel's own; off, neither is there and the kernel is what the front end made of its body.
// imageblock_copy and imageblock_wide have no u32 shared store of their own (their elements are halves) and one barrier each.
TEST(the_imageblock_zero_pass_is_a_loop_of_stores_and_a_barrier_and_the_switch_removes_exactly_that) {
    if (!hasCompiler()) return;
    const auto count = [](const std::string& text, const char* needle) {
        size_t n = 0;
        for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) n++;
        return n;
    };
    for (const char* name : {"imageblock_copy", "imageblock_wide"}) {
        std::vector<uint8_t> bc = bitcodeOf(name);
        CHECK(!bc.empty());
        if (bc.empty()) return;
        std::string why;
        std::string listing[2];
        for (int off = 0; off < 2; off++) {
            if (off != 0) setenv("HAKIOS_METAL_IB_ZERO", "0", 1);
            auto k = compileAir(bc.data(), bc.size(), &why, {});
            unsetenv("HAKIOS_METAL_IB_ZERO");
            CHECK(k != nullptr);
            if (k == nullptr) {
                std::printf("       %s: %s\n", name, why.c_str());
                return;
            }
            listing[off] = k->listing;
            CHECK_EQ(compute::sharedBytesOf(k->kernel, 0, std::array<uint32_t, 3>{16, 16, 1}.data(), 16, 32), k->kernel.imageblockBase + (16u * 32u + 1u) * 8u);
        }
        const std::string &on = listing[0], &off = listing[1];
        CHECK(on != off);
        CHECK_EQ(count(off, "bar.g"), 1u);        // the kernel's own flag-8 barrier
        CHECK_EQ(count(on, "bar.g"), 2u);         // and the zero pass's
        CHECK(off.find("stl.u32 l[") == std::string::npos);
        CHECK(on.find("stl.u32 l[") != std::string::npos);
    }
}

// A slice write to a mip level: the level is its own image slot (nir_air.h image_level_of), taken from the top of the 16
// texture indices, and the kernel says which texture's level it is (KernelTexture::levelOf = index + 1). A level chosen
// at run time (variable_blur_*'s, read from their uniforms) is a switch over the six levels, so all of 1..5 have slots and
// level 0 is the texture's own index; a constant one (here 2) has the one slot and no level 0 at all.
TEST(a_slice_written_to_a_runtime_or_constant_mip_level_gets_a_slot_for_each_level_it_can_name) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("imageblock_lod");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK_EQ(uint32_t(k->kernel.textures[0].kind), uint32_t(kTexImage));
    CHECK_EQ(uint32_t(k->kernel.textures[0].levelOf), 0u);
    for (uint32_t l = 1; l < kImageLevels; l++) {
        const KernelTexture& t = k->kernel.textures[16 - l];
        CHECK_EQ(uint32_t(t.kind), uint32_t(kTexImage));
        CHECK_EQ(uint32_t(t.levelOf), 1u);
        CHECK_EQ(uint32_t(t.level), l);
        CHECK_EQ(uint32_t(t.write), 1u);
        CHECK_EQ(uint32_t(t.bits), 16u);
    }
    CHECK_EQ(uint32_t(k->kernel.textures[10].kind), uint32_t(kTexNone));
    CHECK(k->listing.find("stib") != std::string::npos);

    std::vector<uint8_t> kb = bitcodeOf("imageblock_lodk");
    CHECK(!kb.empty());
    if (kb.empty()) return;
    std::string kw;
    auto c = compileAir(kb.data(), kb.size(), &kw, {});
    CHECK(c != nullptr);
    if (c == nullptr) {
        std::printf("       %s\n", kw.c_str());
        return;
    }
    CHECK_EQ(uint32_t(c->kernel.textures[0].kind), uint32_t(kTexNone));
    CHECK_EQ(uint32_t(c->kernel.textures[15].kind), uint32_t(kTexImage));
    CHECK_EQ(uint32_t(c->kernel.textures[15].levelOf), 1u);
    CHECK_EQ(uint32_t(c->kernel.textures[15].level), 2u);
    CHECK_EQ(uint32_t(c->kernel.textures[14].kind), uint32_t(kTexNone));
}

// The SIMD width: air.get_simdgroup_size.i16 is the hardware's, like air.get_simd_width. The shuffle that takes it as its
// window, simd_shuffle_and_fill_down, stays refused by name (the lane of `filling_data` that fills is unproven), and that
// is what the seven compute_simd_blur_* kernels of QuartzCore stop at now.
TEST(the_simdgroup_size_is_translated_and_the_shuffle_that_fills_is_refused_by_name) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("simd_size");
    CHECK(!bc.empty());
    if (!bc.empty()) {
        std::string why;
        auto k = compileAir(bc.data(), bc.size(), &why, {});
        CHECK(k != nullptr);
        if (k == nullptr) std::printf("       %s\n", why.c_str());
    }
    std::vector<uint8_t> fb = bitcodeOf("simd_fill");
    CHECK(!fb.empty());
    if (!fb.empty()) {
        std::string fw;
        CHECK(compileAir(fb.data(), fb.size(), &fw, {}) == nullptr);
        CHECK(fw.find("air.simd_shuffle_and_fill_down") != std::string::npos);
        CHECK(fw.find("filling_data") != std::string::npos);
    }
}

// The imageblock region starts past the static threadgroup arrays (base 16 here: a [4 x float]), a v4f32 element takes 16
// bytes a thread, and the compiled variant's limits are the hardware's: the dispatch counts base + x * y * 16. A slice
// bigger than the group compiles (the shader clamps the loop to the group's x and y) and is refused at dispatch by name; a
// slice whose pointer is not an element of the imageblock is refused by the front end by name. (tools/mesa/air/air_run.c
// runs imageblock_copy and imageblock_static on softpipe when its build is there; the numbers here are what it relies on.)
TEST(an_imageblock_past_a_static_array_is_placed_after_it_and_a_slice_beyond_the_group_is_refused) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("imageblock_static");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK_EQ(k->kernel.imageblockBytes, 16u);
    CHECK_EQ(k->kernel.imageblockBase, 16u);
    CHECK_EQ(k->kernel.sharedSize, 16u);
    CHECK_EQ(k->kernel.imageblockSliceMax[0], 8u);
    CHECK_EQ(k->kernel.imageblockSliceMax[1], 8u);
    const uint32_t local[3] = {8, 8, 1};
    CHECK_EQ(compute::sharedBytesOf(k->kernel, 0, local), 16u + (8u * 8u + 1u) * 16u);
    // the listing (air_run cannot execute these on softpipe: nir_to_tgsi has no u2u16, which the ushort2 thread id needs):
    // the element store and the slice's load are at the region's base 16 (stl/ldl l[...+16]), element (0,0)'s z at +8 more
    // (the arr[0] copy: stl l[...+24]), and the static array's own store has no offset (it is at 0)
    CHECK(k->listing.find("stl.u32 l[") != std::string::npos);
    // the 16-byte element's store, 4 words, at the region's base (+16); the slice's load of 4 words; and every element address
    // bounded by an unsigned min (the index cut to the block's last element, the slice's base to the region)
    CHECK(k->listing.find("+16], ") != std::string::npos);
    CHECK(k->listing.find("ldl.u32") != std::string::npos);
    CHECK(k->listing.find("min.u") != std::string::npos);
    CHECK(k->listing.find("+24]") != std::string::npos);

    std::vector<uint8_t> ob = bitcodeOf("imageblock_oversize");
    CHECK(!ob.empty());
    if (!ob.empty()) {
        std::string ow;
        auto o = compileAir(ob.data(), ob.size(), &ow, {});
        CHECK(o != nullptr);
        if (o == nullptr) {
            std::printf("       %s\n", ow.c_str());
        } else {
            CHECK_EQ(o->kernel.imageblockSliceMax[0], 16u);
        }
    }

    std::vector<uint8_t> fb = bitcodeOf("imageblock_foreign");
    CHECK(!fb.empty());
    if (!fb.empty()) {
        std::string fw;
        CHECK(compileAir(fb.data(), fb.size(), &fw, {}) == nullptr);
        CHECK(fw.find("not an imageblock element") != std::string::npos);
        if (fw.find("not an imageblock element") == std::string::npos) std::printf("       %s\n", fw.c_str());
    }
}

// clz: the front end's uclz, which ir3 cannot translate -- it reported "Unhandled ALU op: uclz" and ended the process,
// this test binary with it. Compiled now through 31 - ufind_msb, and the words carry no uclz left for ir3 to meet.
TEST(a_kernel_counting_leading_zeros_compiles) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: clz did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("clz_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// A word taken apart into its bytes and put back (bitcast 1 x 32 bits <-> 4 x 8), as mediaserverd's image kernels do:
// the front end refused it and MPS aborted mediaserverd on the refusal, in a loop. It compiles now, through ir3 too.
// simd_is_uniform (air.is_uniform, mediaserverd's CNN kernels): the front end refused it and MPS aborted the
// process. It compiles through ir3 as a vote now; the probe runs it on the GPU.
TEST(a_kernel_asking_whether_a_value_is_uniform_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("uniform_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// pack_float_to_unorm4x8 over a half4 (air.pack.unorm4x8.v4f16, VideoToolbox's scaler that the live wallpaper runs):
// refused by the front end until now, and ir3 lowers the pack itself; the probe runs it on the GPU.
TEST(a_kernel_packing_halves_into_bytes_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("pack_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// a pointer split into a phi per path, each undef over the other's edge (MPS's cnnConvArray_*, which took mediaserverd
// down): the undef is no resource of its own, so the phi is its one defined operand; the probe runs it on the GPU.
TEST(a_kernel_whose_pointer_phis_are_undef_over_an_edge_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("undef_phi_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// an output declared and never written, ahead of the position (hole_vs, as Resident Evil 4's VSGUI): a hole in ir3's
// output table, slot 0 and no register, which is not the position and not an output to link
TEST(an_unwritten_output_is_not_the_position) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("hole_vs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto s = compileStage(bc.data(), bc.size(), &why);
    CHECK(s != nullptr);
    if (s == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK(s->stage.positionRegid != a6xx::kRegidNone);
    CHECK_EQ(s->stage.numOutputs, 2u);
    for (uint32_t i = 0; i < s->stage.numOutputs; i++) CHECK(s->stage.outputs[i].regid != a6xx::kRegidNone);
}

// ten constant buffers read at known offsets: ten pushed ranges, past the eight a Kernel held (Resident Evil 4's
// tonemap pushes 11); every one of them kept, with the buffer it comes from
TEST(a_kernel_pushing_ten_constant_ranges_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("many_ubo_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK_EQ(k->kernel.numUboRanges, 10u);
    uint32_t seen = 0;
    for (uint32_t i = 0; i < k->kernel.numUboRanges; i++) seen |= 1u << k->kernel.uboRanges[i].block;
    CHECK_EQ(seen, 0x7feu);   // buffers 1 to 10
}

// a SIMD-group ballot (Resident Evil 4's culling passes elect a lane with one): refused by the front end until the
// group's width was the driver's to promise; the probe checks the mask on the GPU
TEST(a_kernel_taking_a_ballot_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("ballot_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// [[thread_execution_width]] as a kernel input (Resident Evil 4's mainCS): the SIMD-group's width; the probe checks 64
TEST(a_kernel_taking_its_execution_width_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("width_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// a fragment stage writing [[depth(any)]] (Resident Evil 4's CopyDepthPS): its depth has a register of its own, and the
// stage links with a vertex stage, where it was refused as a depth this did not serve
TEST(a_fragment_stage_writing_depth_compiles_and_links) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> f = bitcodeOf("depth_fs"), v = bitcodeOf("tri_pos_vs");
    CHECK(!f.empty() && !v.empty());
    if (f.empty() || v.empty()) return;
    std::string why;
    std::shared_ptr<CompiledStage> fs = compileStage(f.data(), f.size(), &why), vs = compileStage(v.data(), v.size(), &why);
    CHECK(fs != nullptr && vs != nullptr);
    if (fs == nullptr || vs == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK(fs->stage.depthRegid != a6xx::kRegidNone);
    CHECK(linkProgram(vs, fs, PixelFormat::kRGBA8Unorm, &why) != nullptr);
}

// a second source colour, [[color(0), index(1)]] (Resident Evil 4's dual-source blends): ir3 takes it as DATA1 and
// marks the stage dual-source, the second colour has a register, and the stage links
TEST(a_dual_source_fragment_stage_compiles_and_links) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> f = bitcodeOf("dual_fs"), v = bitcodeOf("tri_color_vs");
    CHECK(!f.empty() && !v.empty());
    if (f.empty() || v.empty()) return;
    std::string why;
    std::shared_ptr<CompiledStage> fs = compileStage(f.data(), f.size(), &why), vs = compileStage(v.data(), v.size(), &why);
    CHECK(fs != nullptr && vs != nullptr);
    if (fs == nullptr || vs == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK(fs->stage.dualSrcBlend != 0);
    CHECK(fs->stage.colorRegid[0] != a6xx::kRegidNone && fs->stage.colorRegid[1] != a6xx::kRegidNone);
    CHECK(linkProgram(vs, fs, PixelFormat::kRGBA8Unorm, &why) != nullptr);
}

TEST(a_kernel_taking_a_word_into_bytes_compiles) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: bytes_id did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("bytes_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// What MTLFunction's -newArgumentEncoderWithBufferIndex: is answered with: argbuf_res's set at [[buffer(0)]] has
// four members, ids 0 to 3, eight bytes apart from 0 (the module's air.struct_type_info). There is no set at
// [[buffer(1)]] -- the function's other buffers are the set's own members, not sets -- and that is refused by name,
// as an index Metal would answer with its assertion. Before this, every such call aborted Resident Evil 4.
// The same layout asked from eight threads at once while kernels compile on them too, as Resident Evil 4 does: every
// answer the single-threaded one. The front end and ir3's compiler object are not reentrant; the layout once ran
// outside the compilers' lock and came back with members missing and set numbers made of garbage.
TEST(argument_buffer_layouts_and_compiles_on_many_threads_agree) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("argbuf_res"), k = bitcodeOf("fill_id");
    CHECK(!bc.empty() && !k.empty());
    if (bc.empty() || k.empty()) return;
    const std::vector<std::pair<uint32_t, uint32_t>> want = {{0, 0}, {1, 8}, {2, 16}, {3, 24}};
    std::atomic<unsigned> wrong{0}, compiled{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; i++) {
        threads.emplace_back([&, i] {
            for (int j = 0; j < 12; j++) {
                if ((i + j) % 3 == 0) {
                    std::string why;
                    if (compileAir(k.data(), k.size(), &why, {}) != nullptr) compiled++;
                    continue;
                }
                std::vector<std::pair<uint32_t, uint32_t>> members;
                std::string why;
                if (!argumentBufferLayout(bc.data(), bc.size(), 0, &members, &why) || members != want) wrong++;
            }
        });
    }
    for (auto& t : threads) t.join();
    CHECK_EQ(wrong.load(), 0u);
    CHECK_EQ(compiled.load(), 32u);
}

TEST(the_layout_of_an_argument_buffer_comes_from_the_metadata) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: argument buffer layouts did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("argbuf_res");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::vector<std::pair<uint32_t, uint32_t>> members;
    std::string why;
    CHECK(argumentBufferLayout(bc.data(), bc.size(), 0, &members, &why));
    const std::vector<std::pair<uint32_t, uint32_t>> want = {{0, 0}, {1, 8}, {2, 16}, {3, 24}};
    CHECK(members == want);
    CHECK(!argumentBufferLayout(bc.data(), bc.size(), 1, &members, &why));
    expectRefusal(why, "argbuf_res has no argument buffer at buffer index 1 (its sets: [0]; 4 resources read)");
    // the C API, with arrays shorter than the set: the count says so
    unsigned ids[2] = {9, 9}, offsets[2] = {9, 9};
    CHECK_EQ(hakios_metal_argument_buffer_layout(bc.data(), bc.size(), 0, ids, offsets, 2), 4);
    CHECK(ids[0] == 0 && ids[1] == 1 && offsets[0] == 0 && offsets[1] == 8);
    CHECK_EQ(hakios_metal_argument_buffer_layout(bc.data(), bc.size(), 1, ids, offsets, 2), -1);
}

// Argument buffers: argbuf_res takes its output buffer, a sampler and two textures as the members of one set at
// [[buffer(0)]]. The set holds the output's GPU address and the sampler's and textures' resource ids, eight bytes a
// member; bindArgumentBuffers puts each at the index the front end allocated -- the output at buffer 0, which is also
// the set's own Metal index, so the set has to be read from the bindings as given. Twins: the two texture words
// swapped bind the textures swapped; a zero word leaves its slot empty (not the set); a set not bound is refused.
TEST(argument_buffer_members_are_bound_from_the_words_in_their_set) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: argument buffers did not run)\n");
        return;
    }
    auto k = compareWithFixture("argbuf_res", kernels::argbuf_res_air, "argbuf_res", "isam");
    if (!k) return;
    Gpu gpu(std::make_unique<FakeGpu>());
    std::string why;
    auto set = newBuffer(gpu, 64, &why);
    auto out = newBuffer(gpu, 4096, &why);
    TextureDesc td;
    td.format = PixelFormat::kR32Float;
    td.width = td.height = 4;
    auto t0 = Texture::make(gpu, td, &why), t1 = Texture::make(gpu, td, &why);
    Sampler s;
    CHECK(makeSampler(SamplerDesc{}, &s, &why));
    CHECK(set != nullptr && out != nullptr && t0 != nullptr && t1 != nullptr);
    if (set == nullptr || out == nullptr || t0 == nullptr || t1 == nullptr) return;
    uint64_t* w = static_cast<uint64_t*>(set->contents());
    auto encode = [&](uint64_t a, uint64_t b, uint64_t c, uint64_t d) { w[0] = a; w[1] = b; w[2] = c; w[3] = d; };
    auto resolve = [&](Bindings* b, std::string* err) {
        b->buffers = {Binding{set.get(), 0}};
        std::vector<std::shared_ptr<const void>> kept;
        return bindArgumentBuffers(k->resources, b, &kept, err);
    };
    encode(out->gpuAddress() + 64, s.id, t0->resourceId(), t1->resourceId());
    Bindings b;
    CHECK(resolve(&b, &why));
    CHECK(b.buffers.size() >= 1 && b.buffers[0].buffer == out.get() && b.buffers[0].offset == 64);
    CHECK(b.textures.size() >= 2 && b.textures[0] == t0.get() && b.textures[1] == t1.get());
    CHECK(b.samplers.size() >= 1 && b.samplers[0] != nullptr && memcmp(b.samplers[0]->words, s.words, 16) == 0);
    encode(out->gpuAddress(), s.id, t1->resourceId(), t0->resourceId());
    Bindings swapped;
    CHECK(resolve(&swapped, &why));
    CHECK(swapped.textures.size() >= 2 && swapped.textures[0] == t1.get() && swapped.textures[1] == t0.get());
    encode(0, s.id, t0->resourceId(), t1->resourceId());
    Bindings none;
    CHECK(resolve(&none, &why));
    CHECK(none.buffers[0].buffer == nullptr);   // emptied: not the set bound at the same index
    Bindings unbound;
    std::vector<std::shared_ptr<const void>> kept;
    CHECK(!bindArgumentBuffers(k->resources, &unbound, &kept, &why));
    CHECK(why.find("argument buffer 0") != std::string::npos);
}

// compileStage's second compilation without ir3's preamble is taken only when it spills less, or as little with fewer
// registers: CoreAnimation's uber shader's numbers, and the ties and losses that keep the first
// A stage compiled for what its constant buffer holds (KnownBuffer): tri_cflat_fs returns the float4 at [[buffer(0)]];
// compiled for 0.25, 0.5, 0.75, 1 it reads no constant at all and writes those four, while the same function compiled
// without the bytes reads them from c0. Bytes too short for the read leave the read in place.
TEST(a_stage_compiled_for_its_constant_buffer_reads_none_of_it) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the constant buffer's known reads did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_cflat_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    const float c[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    KnownBuffer known;
    known.binding = 0;
    known.bytes.assign(reinterpret_cast<const uint8_t*>(c), reinterpret_cast<const uint8_t*>(c) + 16);
    std::string why;
    auto generic = compileStage(bc.data(), bc.size(), &why);
    auto folded = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    CHECK(generic != nullptr && folded != nullptr);
    if (generic == nullptr || folded == nullptr) return;
    CHECK(generic->listing.find("c0.x") != std::string::npos);
    CHECK(folded->listing.find("c0.") == std::string::npos);
    CHECK_EQ(folded->stage.k.constlen, 0u);
    CHECK(folded->listing.find("0x3e800000") != std::string::npos || folded->listing.find("0.250000") != std::string::npos);
    // (the twin: twelve bytes do not hold the float4, so it is read as before)
    known.bytes.resize(12);
    auto partial = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    CHECK(partial != nullptr && partial->listing.find("c0.x") != std::string::npos);
    // (another binding's bytes are not this buffer's)
    known.bytes.assign(reinterpret_cast<const uint8_t*>(c), reinterpret_cast<const uint8_t*>(c) + 16);
    known.binding = 1;
    auto other = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    CHECK(other != nullptr && other->listing.find("c0.x") != std::string::npos);
}

// What a stage's control flow depends on in its constant buffer, and a specialisation that folds that alone: tri_cloop_fs
// adds the float4 at bytes 16 to 31 as many times as the uint at bytes 0 to 3 says. The loop's bound is a control byte,
// the float4 is not; compiled for n = 3 with only the control bytes known, the stage reads the float4 from the buffer
// (c1) and no longer the bound (c0.x) -- and two buffers that differ in the float4 alone are one stage in the cache.
TEST(a_buffers_control_bytes_are_those_its_control_flow_reads) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: no control bytes said)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_cloop_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::vector<uint8_t> mask;
    std::string why;
    CHECK(knownBufferControlBytes(bc.data(), bc.size(), {}, 0, 32, &mask, &why));
    if (mask.size() != 32) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    for (size_t i = 0; i < 32; i++) {
        if (i < 4) CHECK_EQ(mask[i], 1u);
        else CHECK_EQ(mask[i], 0u);
    }
    uint8_t bytes[32] = {};
    const uint32_t n = 3;
    const float a[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    memcpy(bytes, &n, 4);
    memcpy(bytes + 16, a, 16);
    KnownBuffer known;
    known.binding = 0;
    known.bytes.assign(bytes, bytes + 32);
    known.fold = mask;
    auto part = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    CHECK(part != nullptr);
    if (part == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK(part->listing.find("c1.") != std::string::npos || part->listing.find("c4") != std::string::npos);   // (the float4, read)
    CHECK(part->listing.find("0x3e800000") == std::string::npos);                                                  // (not folded)
    // every byte known, as before: nothing read at all
    known.fold.clear();
    auto whole = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    CHECK(whole != nullptr && whole->stage.k.constlen == 0);
    // the cache's name: the float4 changed, the control bytes not -- one stage; the bound changed -- another
    setenv("HAKIOS_METAL_CACHE_SEED", "/nonexistent", 1);
    known.fold = mask;
    const std::string first = stageCacheFileName(bc.data(), bc.size(), {}, 0, &known);
    known.bytes[16] ^= 0x40;
    CHECK(stageCacheFileName(bc.data(), bc.size(), {}, 0, &known) == first);
    known.bytes[0] = 4;
    CHECK(stageCacheFileName(bc.data(), bc.size(), {}, 0, &known) != first);
    unsetenv("HAKIOS_METAL_CACHE_SEED");
}

// Three specialisations of one module at once, as the plug-in's three queues start them: one thread translates the
// module and the two others wait for it and take copies (compiler.cpp: translatedAgain), and each comes out with its own
// buffer's values -- a copy that carried another's folded values, or a thread that took a half-made one, would show
// another's constant or none. (A constant the function does not declare makes the module's key one no test has used.)
TEST(specialisations_of_one_module_at_once_each_fold_their_own_buffer) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: no specialisation ran)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_cflat_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    const FunctionConstants fresh = {FunctionConstant{97, 0x5eed}};
    const float values[3] = {0.125f, 0.375f, 0.625f};
    std::string listings[3];
    std::vector<std::thread> threads;
    for (int i = 0; i < 3; i++) {
        threads.emplace_back([&, i] {
            const float c[4] = {values[i], values[i], values[i], 1.0f};
            KnownBuffer known;
            known.binding = 0;
            known.bytes.assign(reinterpret_cast<const uint8_t*>(c), reinterpret_cast<const uint8_t*>(c) + 16);
            std::string why;
            auto st = compileStage(bc.data(), bc.size(), &why, fresh, 0, &known);
            listings[i] = st != nullptr ? st->listing : "REFUSED: " + why;
        });
    }
    for (auto& t : threads) t.join();
    const char* hex[3] = {"0x3e000000", "0x3ec00000", "0x3f200000"};
    const char* dec[3] = {"0.125000", "0.375000", "0.625000"};
    for (int i = 0; i < 3; i++) {
        CHECK(listings[i].find("c0.") == std::string::npos);
        CHECK(listings[i].find(hex[i]) != std::string::npos || listings[i].find(dec[i]) != std::string::npos);
        for (int j = 0; j < 3; j++) {
            if (j != i) CHECK(listings[i].find(hex[j]) == std::string::npos && listings[i].find(dec[j]) == std::string::npos);
        }
    }
}

TEST(a_stage_compiled_without_the_preamble_is_taken_only_when_it_spills_less) {
    Kernel with{}, without{};
    with.pvtmemSize = 512, with.maxReg = 47;
    without.pvtmemSize = 0, without.maxReg = 20;
    CHECK(preferWithoutPreamble(with, without));
    without.pvtmemSize = 512, without.maxReg = 47;
    CHECK(!preferWithoutPreamble(with, without));   // the same: the first
    without.maxReg = 40;
    CHECK(preferWithoutPreamble(with, without));    // as much spilled, fewer registers
    without.pvtmemSize = 1024, without.maxReg = 10;
    CHECK(!preferWithoutPreamble(with, without));   // more spilled, whatever its registers
}

// whether a stage writes its device buffers, which decides whether its draws may be replayed tile by tile in GMEM:
// tri_dbuf_fs only reads one, tri_dwrite_fs (its twin) stores into it too
TEST(a_stage_that_writes_its_device_buffers_is_told_from_one_that_reads_them) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the device-buffer writes did not run)\n");
        return;
    }
    std::string why;
    auto reads = compileStage(kernels::tri_dbuf_fs_bc, kernels::tri_dbuf_fs_bc_size, &why);
    CHECK(reads != nullptr);
    auto writes = compileStage(kernels::tri_dwrite_fs_bc, kernels::tri_dwrite_fs_bc_size, &why);
    CHECK(writes != nullptr);
    if (writes == nullptr) std::printf("       %s\n", why.c_str());
    CHECK(reads != nullptr && !reads->writesMemory);
    CHECK(writes != nullptr && writes->writesMemory);
}

// The compiled-stage cache (compileStage, HAKIOS_METAL_CACHE and HAKIOS_METAL_CACHE_SEED): a stage compiled once is
// filed in the writable directory and comes back word for word; filed instead in a read-only seed directory (the
// system image's, from an earlier boot) it is found there, after a seed that does not exist, and nothing is compiled
// or written into the writable directory -- the window server's first minute without its 66 to 103 compiles
// A stage that calls a visible function it only declares (linked_fs: `custom_fn.MTL_VISIBLE_FN_REF`, as RenderBox's
// custom effects do) compiles with the function linked by its name, and is refused without it -- by that name, or
// with only a function of another name linked. (components/metal/tools/air/linked_fs.ll runs it on softpipe with air_run.)
TEST(a_stage_that_calls_a_function_it_only_declares_compiles_with_it_linked) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: nothing linked)\n");
        return;
    }
    std::vector<uint8_t> fs = bitcodeOf("linked_fs"), fn = bitcodeOf("linked_fn");
    CHECK(!fs.empty() && !fn.empty());
    if (fs.empty() || fn.empty()) return;
    std::string why;
    CHECK(compileStage(fs.data(), fs.size(), &why) == nullptr);
    CHECK(why.find("links as custom_fn") != std::string::npos);
    {
        LinkedScope scope({LinkedFunction{"custom_fn", fn}});
        why.clear();
        std::shared_ptr<CompiledStage> s = compileStage(fs.data(), fs.size(), &why);
        CHECK(s != nullptr);
        if (s == nullptr) std::printf("       %s\n", why.c_str());
    }
    {
        LinkedScope scope({LinkedFunction{"other_fn", fn}});
        why.clear();
        CHECK(compileStage(fs.data(), fs.size(), &why) == nullptr);
        CHECK(why.find("1 linked") != std::string::npos);
    }
}

// A call through a visible function table (vft_fs: RenderBox's uber_fragment behind has_function_table, CoreImage's
// ubershader): Adreno has no indirect call, so it compiles to a switch over the functions the pipeline links, on the
// low word of the entry's handle -- one more than the function's place in the linked order, zero for none. The table
// is a device buffer of the shader only when something reads it, and a pipeline that links nothing has nothing a
// handle could name. (components/metal/plugin/tools/mesa/air/air_intrinsics.c, function_table_op.)
TEST(a_call_through_a_visible_function_table_compiles_to_a_switch_over_the_linked_functions) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: nothing compiled)\n");
        return;
    }
    std::vector<uint8_t> fs = bitcodeOf("vft_fs"), a = bitcodeOf("vft_fn_a"), b = bitcodeOf("vft_fn_b");
    CHECK(!fs.empty() && !a.empty() && !b.empty());
    if (fs.empty() || a.empty() || b.empty()) return;
    auto tables = [](const CompiledStage& s) {
        int n = 0;
        for (const Resource& r : s.resources)
            if (r.kind == Resource::kDeviceBuffer && r.index == 3 && r.read && !r.write) n++;
        return n;
    };
    std::string why;
    std::shared_ptr<CompiledStage> none = compileStage(fs.data(), fs.size(), &why);
    CHECK(none != nullptr);
    if (none == nullptr) std::printf("       %s\n", why.c_str());
    if (none == nullptr) return;
    CHECK_EQ(tables(*none), 0);   // links nothing: the null function, no table read, none to bind
    std::shared_ptr<CompiledStage> two, swapped, one;
    {
        LinkedScope scope({LinkedFunction{"custom_fn", a}, LinkedFunction{"custom_fn2", b}});
        two = compileStage(fs.data(), fs.size(), &why);
        CHECK(two != nullptr);
        if (two == nullptr) std::printf("       %s\n", why.c_str());
    }
    {
        // the order is the handle numbering: the same two functions the other way round are another stage
        LinkedScope scope({LinkedFunction{"custom_fn2", b}, LinkedFunction{"custom_fn", a}});
        swapped = compileStage(fs.data(), fs.size(), &why);
        CHECK(swapped != nullptr);
    }
    {
        LinkedScope scope({LinkedFunction{"custom_fn", a}});
        one = compileStage(fs.data(), fs.size(), &why);
        CHECK(one != nullptr);
    }
    if (two == nullptr || swapped == nullptr || one == nullptr) return;
    CHECK_EQ(tables(*two), 1);
    CHECK_EQ(tables(*swapped), 1);
    CHECK_EQ(tables(*one), 1);
    CHECK(two->words != none->words);
    CHECK(two->words != swapped->words);
    CHECK(two->words != one->words);
    CHECK(two->name != swapped->name || two->words != swapped->words);
}

// A function used as a value, called through a pointer (fnptr_fs: RenderBox hands custom_fn to custom_effect_color so):
// the call of the function by its name, which linked_fs makes directly -- the same stage, word for word.
TEST(a_function_handed_down_as_a_pointer_is_called_as_if_by_name) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: nothing compiled)\n");
        return;
    }
    std::vector<uint8_t> direct = bitcodeOf("linked_fs"), through = bitcodeOf("fnptr_fs"), fn = bitcodeOf("linked_fn");
    CHECK(!direct.empty() && !through.empty() && !fn.empty());
    if (direct.empty() || through.empty() || fn.empty()) return;
    LinkedScope scope({LinkedFunction{"custom_fn", fn}});
    std::string why;
    std::shared_ptr<CompiledStage> a = compileStage(direct.data(), direct.size(), &why);
    std::shared_ptr<CompiledStage> b = compileStage(through.data(), through.size(), &why);
    CHECK(a != nullptr && b != nullptr);
    if (b == nullptr) std::printf("       %s\n", why.c_str());
    if (a == nullptr || b == nullptr) return;
    CHECK(a->words == b->words);
}

TEST(a_compiled_stage_comes_back_from_the_cache_and_from_a_seed) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_flat_vs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    char base[] = "/tmp/hakios-metal-cache-test-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    const std::string writable = std::string(base) + "/w", seed = std::string(base) + "/seed", other = std::string(base) + "/o";
    for (const std::string& d : {writable, seed, other}) CHECK(mkdir(d.c_str(), 0755) == 0);
    auto files = [](const std::string& d) {
        std::vector<std::string> out;
        if (DIR* dir = opendir(d.c_str())) {
            while (dirent* e = readdir(dir)) {
                if (e->d_name[0] != '.') out.push_back(e->d_name);
            }
            closedir(dir);
        }
        return out;
    };
    std::string why;
    setenv("HAKIOS_METAL_CACHE", writable.c_str(), 1);
    unsetenv("HAKIOS_METAL_CACHE_SEED");
    auto first = compileStage(bc.data(), bc.size(), &why);
    CHECK(first != nullptr);
    const std::vector<std::string> filed = files(writable);
    CHECK_EQ(filed.size(), size_t(1));
    auto again = compileStage(bc.data(), bc.size(), &why);
    CHECK(again != nullptr && first != nullptr && again->words == first->words && again->stage.k.numWords == first->stage.k.numWords);
    if (filed.size() == 1) {
        CHECK(rename((writable + "/" + filed[0]).c_str(), (seed + "/" + filed[0]).c_str()) == 0);
        setenv("HAKIOS_METAL_CACHE", other.c_str(), 1);
        setenv("HAKIOS_METAL_CACHE_SEED", (std::string(base) + "/none:" + seed).c_str(), 1);
        auto seeded = compileStage(bc.data(), bc.size(), &why);
        CHECK(seeded != nullptr && first != nullptr && seeded->words == first->words);
        CHECK(files(other).empty());   // found in the seed: not compiled, so not written
        // a seed only, no writable directory: still read
        unsetenv("HAKIOS_METAL_CACHE");
        auto only = compileStage(bc.data(), bc.size(), &why);
        CHECK(only != nullptr && first != nullptr && only->words == first->words);
        // and a damaged stage in the seed is not taken: compiled instead
        FILE* f = fopen((seed + "/" + filed[0]).c_str(), "r+b");
        CHECK(f != nullptr);
        if (f != nullptr) {
            fseek(f, 0, SEEK_END);
            const long n = ftell(f);
            CHECK(ftruncate(fileno(f), n - 3) == 0);
            fclose(f);
        }
        setenv("HAKIOS_METAL_CACHE", other.c_str(), 1);
        auto recompiled = compileStage(bc.data(), bc.size(), &why);
        CHECK(recompiled != nullptr && first != nullptr && recompiled->words == first->words);
        CHECK_EQ(files(other).size(), size_t(1));
    }
    unsetenv("HAKIOS_METAL_CACHE");
    unsetenv("HAKIOS_METAL_CACHE_SEED");
    for (const std::string& d : {writable, seed, other}) {
        for (const std::string& n : files(d)) remove((d + "/" + n).c_str());
        rmdir(d.c_str());
    }
    rmdir(base);
}

// a constant's upper 8 bytes (a uint4's second half) are part of its stage's name: two constants that differ only there are two stages
TEST(a_constant_upper_bytes_name_their_own_stage) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_cflat_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    char base[] = "/tmp/hakios-metal-hi-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    setenv("HAKIOS_METAL_CACHE", base, 1);
    unsetenv("HAKIOS_METAL_CACHE_SEED");
    auto stages = [&] {
        std::vector<std::string> out;
        if (DIR* dir = opendir(base)) {
            while (dirent* e = readdir(dir)) {
                const std::string n = e->d_name;
                if (n.size() > 6 && n.compare(n.size() - 6, 6, ".stage") == 0) out.push_back(n);
            }
            closedir(dir);
        }
        return out;
    };
    const FunctionConstants lo = {FunctionConstant{97, 0x5eed, 1}}, hi = {FunctionConstant{97, 0x5eed, 2}};
    std::string why;
    CHECK(compileStage(bc.data(), bc.size(), &why, lo) != nullptr);
    CHECK(compileStage(bc.data(), bc.size(), &why, hi) != nullptr);
    CHECK_EQ(stages().size(), size_t(2));
    CHECK(compileStage(bc.data(), bc.size(), &why, lo) != nullptr);
    CHECK_EQ(stages().size(), size_t(2));
    unsetenv("HAKIOS_METAL_CACHE");
    for (const std::string& n : stages()) remove((std::string(base) + "/" + n).c_str());
    rmdir(base);
}

TEST(a_cached_stage_is_given_without_a_compile_and_a_miss_compiles_nothing) {
    // cachedStage (metal_specsync=3's draw-thread lookup) reads the cache and never compiles: a miss is nullptr
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_flat_vs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    char base[] = "/tmp/hakios-metal-cached-test-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    unsetenv("HAKIOS_METAL_CACHE");
    unsetenv("HAKIOS_METAL_CACHE_SEED");
    CHECK(cachedStage(bc.data(), bc.size()) == nullptr);
    auto count = [&] {
        size_t n = 0;
        if (DIR* dir = opendir(base)) {
            while (dirent* e = readdir(dir)) {
                if (e->d_name[0] != '.') n++;
            }
            closedir(dir);
        }
        return n;
    };
    setenv("HAKIOS_METAL_CACHE", base, 1);
    uint64_t misses = compileStats().misses;
    CHECK(cachedStage(bc.data(), bc.size()) == nullptr);
    CHECK_EQ(count(), size_t(0));
    CHECK_EQ(uint64_t(compileStats().misses), misses);
    std::string why;
    auto compiled = compileStage(bc.data(), bc.size(), &why);
    CHECK(compiled != nullptr);
    CHECK_EQ(count(), size_t(1));
    misses = compileStats().misses;
    auto cached = cachedStage(bc.data(), bc.size());
    CHECK(cached != nullptr);
    CHECK(cached != nullptr && compiled != nullptr && cached->words == compiled->words && cached->stage.k.numWords == compiled->stage.k.numWords);
    CHECK_EQ(uint64_t(compileStats().misses), misses);
    unsetenv("HAKIOS_METAL_CACHE");
    if (DIR* dir = opendir(base)) {
        std::vector<std::string> names;
        while (dirent* e = readdir(dir)) {
            if (e->d_name[0] != '.') names.push_back(e->d_name);
        }
        closedir(dir);
        for (const std::string& n : names) remove((std::string(base) + "/" + n).c_str());
    }
    rmdir(base);
}

TEST(a_cached_stage_that_does_not_hold_together_is_compiled_again) {
    // The cache's files are read back as they lie: a count that its file cannot hold (four billion words) was a vector
    // resized to it before anything was checked, and a Stage past compileStage's limits (1000 inputs, which the draw
    // walks in an array of 34) was handed to the draw. Each is compiled again now, as is a file that someone other than
    // this user or root may write.
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_flat_vs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    char base[] = "/tmp/hakios-metal-cache-test-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    setenv("HAKIOS_METAL_CACHE", base, 1);
    unsetenv("HAKIOS_METAL_CACHE_SEED");
    std::string why;
    auto first = compileStage(bc.data(), bc.size(), &why);
    CHECK(first != nullptr);
    std::string file;
    if (DIR* dir = opendir(base)) {
        while (dirent* e = readdir(dir)) {
            if (e->d_name[0] != '.') file = std::string(base) + "/" + e->d_name;
        }
        closedir(dir);
    }
    CHECK(!file.empty());
    // the file as compileStage wrote it, with N bytes at AT replaced and its checksum (at 4, FNV-1a of what is behind the
    // 12-byte header) set again: what the reader does with bytes that hold together is what is tested
    auto patched = [&](long at, const void* bytes, size_t n) {
        FILE* f = fopen(file.c_str(), "r+b");
        CHECK(f != nullptr);
        if (f == nullptr) return;
        CHECK(fseek(f, at, SEEK_SET) == 0);
        CHECK_EQ(fwrite(bytes, 1, n, f), n);
        CHECK(fseek(f, 12, SEEK_SET) == 0);
        uint64_t h = 0xcbf29ce484222325ull;
        for (int ch = fgetc(f); ch != EOF; ch = fgetc(f)) h = (h ^ uint8_t(ch)) * 0x100000001b3ull;
        CHECK(fseek(f, 4, SEEK_SET) == 0);
        CHECK_EQ(fwrite(&h, 1, sizeof(h), f), sizeof(h));
        fclose(f);
    };
    const long words = long(12 + sizeof(Stage));                      // (the magic and checksum, the Stage, then the words' count)
    const long inputs = long(12 + offsetof(Stage, numInputs));
    if (first != nullptr && !file.empty()) {
        const uint32_t huge = 0xfffffff0u, many = 1000;
        patched(words, &huge, 4);
        auto a = compileStage(bc.data(), bc.size(), &why);
        CHECK(a != nullptr && a->words == first->words);
        patched(inputs, &many, 4);
        auto b = compileStage(bc.data(), bc.size(), &why);
        CHECK(b != nullptr && b->stage.numInputs == first->stage.numInputs && b->words == first->words);
        // a stage with a name of its own, good in every other way, in a file others may write: not taken
        auto c = compileStage(bc.data(), bc.size(), &why);   // (from the file written just now)
        CHECK(c != nullptr && c->name == first->name);
        // (the file ends with the name and the listing, each after its length)
        struct stat st;
        CHECK(stat(file.c_str(), &st) == 0);
        const long at = long(st.st_size) - long(first->listing.size()) - 4 - long(first->name.size());
        CHECK(!first->name.empty());
        if (!first->name.empty()) {
            const char other = first->name[0] == 'x' ? 'y' : 'x';
            patched(at, &other, 1);
            auto mine = compileStage(bc.data(), bc.size(), &why);
            CHECK(mine != nullptr && mine->name != first->name);   // (this user's own file: taken, the name with it)
            CHECK(chmod(file.c_str(), 0666) == 0);
            auto open = compileStage(bc.data(), bc.size(), &why);
            CHECK(open != nullptr && open->name == first->name);
        }
    }
    unsetenv("HAKIOS_METAL_CACHE");
    if (DIR* dir = opendir(base)) {
        while (dirent* e = readdir(dir)) {
            if (e->d_name[0] != '.') remove((std::string(base) + "/" + e->d_name).c_str());
        }
        closedir(dir);
    }
    rmdir(base);
}

// The slice write spread over the group (boot-arg metal_ib_parallel, HAKIOS_METAL_IB_PARALLEL read at each compile). The
// AIR guards the call by `if (tid.x | tid.y) == 0` after the flag-8 barrier: one thread copies W * H elements. Where the
// guarded block is only that call with operands every thread has the same (imageblock_copy, _wide, _lodk: a constant size,
// a destination from the group position), the guard's branch is made unconditional and elements lid, lid + N, ... go to
// thread lid -- so the ir3 loses the compare of the thread's position with zero (cmps.s.eq) and keeps every other
// store: the same number of typed image stores (stib), threadgroup loads (ldl) and barriers. Off, or where the shape does
// not match (the destination or the level reads the thread's own position: imageblock_pertid, imageblock_lod; no barrier before the guard:
// imageblock_nobar; a per-thread return between the barrier and the guard, or before the barrier: imageblock_exit, imageblock_exit_early) the compare stays and the loop is thread (0,0)'s alone.
TEST(the_slice_write_behind_a_thread_zero_guard_is_spread_over_the_group_and_the_switch_removes_exactly_that) {
    if (!hasCompiler()) return;
    const auto count = [](const std::string& text, const char* needle) {
        size_t n = 0;
        for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) n++;
        return n;
    };
    struct Case { const char* name; bool spread; };
    for (const Case& c : {Case{"imageblock_copy", true}, Case{"imageblock_wide", true}, Case{"imageblock_lodk", true},
                          Case{"imageblock_lod", false}, Case{"imageblock_pertid", false}, Case{"imageblock_nobar", false},
                          Case{"imageblock_exit", false}, Case{"imageblock_exit_early", false}}) {
        std::vector<uint8_t> bc = bitcodeOf(c.name);
        CHECK(!bc.empty());
        if (bc.empty()) return;
        std::string listing[2];
        for (int off = 0; off < 2; off++) {
            if (off != 0) setenv("HAKIOS_METAL_IB_PARALLEL", "0", 1);
            std::string why;
            auto k = compileAir(bc.data(), bc.size(), &why, {});
            unsetenv("HAKIOS_METAL_IB_PARALLEL");
            CHECK(k != nullptr);
            if (k == nullptr) {
                std::printf("       %s: %s\n", c.name, why.c_str());
                return;
            }
            listing[off] = k->listing;
        }
        const std::string &on = listing[0], &off = listing[1];
        // what the switch must never change: the stores, the loads, the guard's own compare in the serial form
        CHECK_EQ(count(on, "stib"), count(off, "stib"));
        CHECK_EQ(count(on, "ldl."), count(off, "ldl."));
        CHECK_EQ(count(on, "bar.g"), count(off, "bar.g"));
        CHECK(count(off, "cmps.s.eq") >= 1);      // thread (0,0)'s test, in the serial form
        if (c.spread) {
            CHECK(on != off);
            CHECK_EQ(count(on, "cmps.s.eq") + 1, count(off, "cmps.s.eq"));   // the guard's compare and branch are gone, nothing else (a switch on the level would compare too)
        } else {
            CHECK_EQ(count(on, "cmps.s.eq"), count(off, "cmps.s.eq"));   // still guarded
        }
    }
    // no barrier before the guard: nothing about the kernel is proved, so on and off are the same code (the zero pass is not skipped either)
    std::vector<uint8_t> nb = bitcodeOf("imageblock_nobar");
    CHECK(!nb.empty());
    if (nb.empty()) return;
    std::string why;
    auto on = compileAir(nb.data(), nb.size(), &why, {});
    setenv("HAKIOS_METAL_IB_PARALLEL", "0", 1);
    auto off = compileAir(nb.data(), nb.size(), &why, {});
    unsetenv("HAKIOS_METAL_IB_PARALLEL");
    CHECK(on != nullptr && off != nullptr);
    if (on != nullptr && off != nullptr) CHECK(on->listing == off->listing);
}

// The zero pass that every thread's own store makes unnecessary (air_intrinsics.c, zero_pass_may_be_skipped): a kernel that
// stores its whole element at the thread's own position before the flag-8 barrier, reads nothing but the guarded slice write,
// and cannot leave before the barrier, tests at run time whether the group covers the block (W <= group.x, H <= group.y) and
// jumps over the zero loop and its barrier if so. imageblock_pertid is such a kernel (its slice write stays serial and does not
// touch the proof); imageblock_nobar reads before any barrier and keeps the pass without a test. The test is the one more
// compare of a threadgroup dimension (cmps.u.ge) and one more branch that the proven kernel has.
TEST(the_zero_pass_is_jumped_over_at_run_time_only_for_a_kernel_that_overwrites_every_element_first) {
    if (!hasCompiler()) return;
    const auto count = [](const std::string& text, const char* needle) {
        size_t n = 0;
        for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) n++;
        return n;
    };
    std::string listing[3];   // pertid on, pertid with the switch off, nobar on
    const char* names[3] = {"imageblock_pertid", "imageblock_pertid", "imageblock_nobar"};
    for (int i = 0; i < 3; i++) {
        std::vector<uint8_t> bc = bitcodeOf(names[i]);
        CHECK(!bc.empty());
        if (bc.empty()) return;
        if (i == 1) setenv("HAKIOS_METAL_IB_PARALLEL", "0", 1);
        std::string why;
        auto k = compileAir(bc.data(), bc.size(), &why, {});
        unsetenv("HAKIOS_METAL_IB_PARALLEL");
        CHECK(k != nullptr);
        if (k == nullptr) {
            std::printf("       %s: %s\n", names[i], why.c_str());
            return;
        }
        listing[i] = k->listing;
        // the pass is in the code either way, a loop of u32 stores and its barrier
        CHECK(listing[i].find("stl.u32 l[") != std::string::npos);
        CHECK_EQ(count(listing[i], "bar.g"), i == 2 ? 1u : 2u);   // (imageblock_nobar has no barrier of its own)
    }
    CHECK(listing[0] != listing[1]);
    CHECK(count(listing[0], "br ") > count(listing[1], "br "));     // the jump over the pass
    CHECK(count(listing[0], "br ") > count(listing[2], "br "));
}

// NIR text of a kernel, from the air2nir the build was made against (-DHM_AIR2NIR, MESA=1 only): "" when there is none
static std::string nirOf(const char* kernel) {
    std::string text;
#ifdef HM_AIR2NIR
    std::string cmd = std::string(HM_AIR2NIR) + " out/host/kernels/" + kernel + ".bc 2>&1";
    if (FILE* p = popen(cmd.c_str(), "r")) {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, p)) > 0) text.append(buf, n);
        pclose(p);
    }
#else
    (void)kernel;
#endif
    return text;
}

// sincos's two results go the right way (tri_sincos_vs): the cosine through the pointer, the sine as the call's value. The
// compile check in compiler_matches_the_stage_fixtures would pass with the two swapped; this one reads air2nir's NIR, so it
// runs only where that tool is (make test MESA=1).
TEST(sincos_stores_the_cosine_through_its_pointer_and_returns_the_sine) {
    if (!hasCompiler()) return;
    const std::string nir = nirOf("tri_sincos_vs");
    if (nir.empty()) {
        std::printf("       (no air2nir in this build: which sincos result is stored is not checked)\n");
        return;
    }
    const auto defOf = [&](const char* op) -> std::string {   // "%N" of the line "%N = OP %..."
        const size_t at = nir.find(std::string(" = ") + op + " %");
        if (at == std::string::npos) return "";
        const size_t s = nir.rfind('%', at);
        return s == std::string::npos ? "" : nir.substr(s, at - s);
    };
    const std::string sn = defOf("fsin"), cs = defOf("fcos");
    CHECK(!sn.empty());
    CHECK(!cs.empty());
    CHECK(nir.find("@store_scratch (" + cs + ",") != std::string::npos);
    CHECK(nir.find("@store_scratch (" + sn + ",") == std::string::npos);
}

// The slice write's per-element division is done once: the loop of a 33-element slice (11 x 3) starts at the thread's
// local_invocation_index and steps by the group's size (x * y * z), the column and row carried along (x += N % sx, a carry
// into y when x passes sx) instead of i % sx and i / sx each time. Read off air2nir's NIR, so it is checked only where that
// tool is (make test MESA=1): the ISA does not say which register is the start and which is the stride. What is NOT proved
// here is the arithmetic of the loop for a given group (no dispatch runs): that is the induction in air_intrinsics.c's comment.
TEST(the_parallel_slice_loop_starts_at_the_local_index_steps_by_the_group_size_and_divides_only_before_the_loop) {
    if (!hasCompiler()) return;
    const std::string nir = nirOf("imageblock_slice33");
    if (nir.empty()) {
        std::printf("       (no air2nir in this build: the loop's start and stride are not checked)\n");
        return;
    }
    std::vector<std::string> lines;
    for (size_t at = 0; at < nir.size();) {
        size_t e = nir.find('\n', at);
        if (e == std::string::npos) e = nir.size();
        lines.push_back(nir.substr(at, e - at));
        at = e + 1;
    }
    const auto def = [&](const std::string& id) -> std::string {   // the line that defines %id
        for (const std::string& l : lines)
            if (l.find(" %" + id + " = ") != std::string::npos) return l;
        return "";
    };
    // the slice loop's own values: the last local_invocation_index load (the zero pass has the first)
    std::string lid;
    size_t lastImageStore = 0, lastDiv = 0, firstUmod = lines.size();
    unsigned umods = 0, udivs = 0;
    std::string strideId;
    for (size_t i = 0; i < lines.size(); i++) {
        const std::string& l = lines[i];
        size_t eq = l.find(" = ");
        if (l.find("@load_local_invocation_index") != std::string::npos && eq != std::string::npos) {
            size_t pc = l.rfind('%', eq);
            lid = l.substr(pc + 1, eq - pc - 1);
        }
        if (l.find("@image_store") != std::string::npos) lastImageStore = i;
        for (const char* op : {" umod ", " udiv "}) {
            if (l.find(op) == std::string::npos) continue;
            if (op[1] == 'u' && op[2] == 'm') { umods++; if (i < firstUmod) firstUmod = i; } else udivs++;
            lastDiv = i;
        }
    }
    CHECK(!lid.empty());
    // x0 = lid % sx, y0 = lid / sx; step = N % sx, N / sx: two of each, all before the loop's image store
    CHECK_EQ(umods, 2u);
    CHECK_EQ(udivs, 2u);
    CHECK(lastDiv < lastImageStore);
    bool startX = false, startY = false, stepX = false, stepY = false, advances = false;
    for (const std::string& l : lines) {
        for (const char* op : {"umod", "udiv"}) {
            size_t at = l.find(std::string(" = ") + op + " %");
            if (at == std::string::npos) continue;
            const std::string a = l.substr(at + 4 + 4 + 1, l.find(',', at) - (at + 4 + 4 + 1));
            const bool isMod = op[1] == 'm';
            if (a == lid) (isMod ? startX : startY) = true;
            else if (def(a).find(" = imul ") != std::string::npos) { (isMod ? stepX : stepY) = true; strideId = a; }
        }
    }
    CHECK(startX && startY);      // the start: the local index, divided once
    CHECK(stepX && stepY);        // the stride: the product of the group's three extents, divided once
    for (const std::string& l : lines)   // i + N: the index itself advances by the same stride
        if (!strideId.empty() && l.find(" = iadd ") != std::string::npos && l.find(", %" + strideId) != std::string::npos) advances = true;
    CHECK(advances);
    // the stride really is x * y * z of load_workgroup_size
    CHECK(!strideId.empty() && def(strideId).find(" = imul ") != std::string::npos);
    CHECK(nir.find("@load_workgroup_size") != std::string::npos);
}

// The entry point's zero pass is emitted once: a kernel that calls an in-module helper twice (imageblock_helper, inlined at
// both) has one zero loop and the two barriers (the pass's and the flag-8 one), not a pass and a barrier at each call
// (air_to_nir.c, callee_depth: before, backdrop_capture_compute_tile_lph ran 13). In the ISA the barriers and the u32 zero
// stores are the same as imageblock_copy's; in the NIR (where air2nir is built) there is one ibzero and two barriers.
TEST(an_inlined_helper_does_not_bring_its_own_zero_pass_and_barrier) {
    if (!hasCompiler()) return;
    const auto count = [](const std::string& text, const char* needle) {
        size_t n = 0;
        for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) n++;
        return n;
    };
    std::string listing[2];
    const char* names[2] = {"imageblock_copy", "imageblock_helper"};
    for (int i = 0; i < 2; i++) {
        std::vector<uint8_t> bc = bitcodeOf(names[i]);
        CHECK(!bc.empty());
        if (bc.empty()) return;
        std::string why;
        auto k = compileAir(bc.data(), bc.size(), &why, {});
        CHECK(k != nullptr);
        if (k == nullptr) {
            std::printf("       %s: %s\n", names[i], why.c_str());
            return;
        }
        listing[i] = k->listing;
    }
    CHECK_EQ(count(listing[1], "bar.g"), 2u);
    CHECK_EQ(count(listing[1], "bar.g"), count(listing[0], "bar.g"));
    CHECK_EQ(count(listing[1], "stl.u32 l["), count(listing[0], "stl.u32 l["));
    const std::string nir = nirOf("imageblock_helper");
    if (nir.empty()) return;
    CHECK_EQ(count(nir, "decl_var  INTERP_MODE_NONE none uint ibzero"), 1u);
    CHECK_EQ(count(nir, "@barrier"), 2u);
}

// zero_pass_may_be_skipped looks at the entry function only: a helper that calls air.imageblock_data and loads element (0,0)
// before the barrier (imageblock_callee) would read an element nobody has stored if the pass were skipped. Any call of a
// module function keeps the pass: the compile with the switch on is the one with it off (nothing is proved, nothing is
// spread: the slice's destination reads the thread's position, as imageblock_pertid's).
TEST(a_helper_that_reads_the_imageblock_keeps_the_zero_pass) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("imageblock_callee");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto on = compileAir(bc.data(), bc.size(), &why, {});
    setenv("HAKIOS_METAL_IB_PARALLEL", "0", 1);
    auto off = compileAir(bc.data(), bc.size(), &why, {});
    unsetenv("HAKIOS_METAL_IB_PARALLEL");
    CHECK(on != nullptr && off != nullptr);
    if (on != nullptr && off != nullptr) CHECK(on->listing == off->listing);
}

// ---- the writable stage cache across processes and its limits (stageCacheSave) ----

namespace {

std::vector<std::string> cacheFilesIn(const std::string& d) {
    std::vector<std::string> out;
    if (DIR* dir = opendir(d.c_str())) {
        while (dirent* e = readdir(dir)) {
            if (e->d_name[0] != '.') out.push_back(e->d_name);
        }
        closedir(dir);
    }
    return out;
}

size_t countSuffix(const std::vector<std::string>& v, const char* suffix) {
    size_t n = 0, k = strlen(suffix);
    for (const std::string& s : v) n += s.size() >= k && s.compare(s.size() - k, k, suffix) == 0;
    return n;
}

void removeCacheDir(const std::string& d) {
    for (const std::string& n : cacheFilesIn(d)) remove((d + "/" + n).c_str());
    rmdir(d.c_str());
}

}  // namespace

// A process of its own, run by the test below with a cache directory in the environment: it tells the name its stage
// has and whether the stage came from the directory (HM_TEST_CHILD names the file it reports into; unset, it is a no-op).
TEST(stage_cache_child_probe) {
    const char* report = getenv("HM_TEST_CHILD");
    if (report == nullptr || !hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("tri_flat_vs");
    std::string why;
    const std::string name = stageCacheFileName(bc.data(), bc.size(), {}, 0, nullptr);
    const uint64_t hits0 = compileStats().hitsCache, miss0 = compileStats().misses;
    auto s = compileStage(bc.data(), bc.size(), &why);
    if (FILE* f = fopen(report, "w")) {
        fprintf(f, "%s %d %llu %llu\n", name.c_str(), s != nullptr, (unsigned long long)(compileStats().hitsCache - hits0),
                (unsigned long long)(compileStats().misses - miss0));
        fclose(f);
    }
}

TEST(a_stage_saved_by_one_process_is_a_hit_in_another_with_the_same_name) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    char base[] = "/tmp/hakios-metal-xproc-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    chmod(base, 0700);
    const std::string report = std::string(base) + ".report";
    auto child = [&](const char* order) {
        pid_t pid = fork();
        if (pid == 0) {
            unlink(report.c_str());
            setenv("HAKIOS_METAL_CACHE", base, 1);
            unsetenv("HAKIOS_METAL_CACHE_SEED");
            setenv("HM_TEST_CHILD", report.c_str(), 1);
            // (a different environment order: the name must not depend on what the process happens to hold)
            setenv(order, "x", 1);
            execl("/proc/self/exe", "tests", "stage_cache_child_probe", (char*)nullptr);
            _exit(127);
        }
        int st = 0;
        waitpid(pid, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
        std::string name;
        int ok = 0;
        unsigned long long hit = 0, miss = 0;
        char buf[128] = "";
        if (FILE* f = fopen(report.c_str(), "r")) {
            if (fscanf(f, "%127s %d %llu %llu", buf, &ok, &hit, &miss) != 4) ok = -1;
            fclose(f);
        }
        return std::make_tuple(std::string(buf), ok, hit, miss);
    };
    auto a = child("AAA_ORDER");
    auto b = child("ZZZ_ORDER");
    CHECK(std::get<1>(a) == 1 && std::get<1>(b) == 1);
    CHECK(std::get<0>(a) == std::get<0>(b) && !std::get<0>(a).empty());
    CHECK_EQ(std::get<3>(a), 1ull);   // the first boot compiles ...
    CHECK_EQ(std::get<2>(b), 1ull);   // ... and the second finds it
    CHECK_EQ(std::get<3>(b), 0ull);
    const auto files = cacheFilesIn(base);
    CHECK_EQ(files.size(), size_t(1));
    CHECK_EQ(countSuffix(files, ".stage"), size_t(1));
    unlink(report.c_str());
    removeCacheDir(base);
}

TEST(two_processes_saving_one_stage_at_once_leave_a_whole_file_and_no_temporaries) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_flat_vs");
    CHECK(!bc.empty());
    char base[] = "/tmp/hakios-metal-race-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    chmod(base, 0700);
    const std::string name = stageCacheFileName(bc.data(), bc.size(), {}, 0, nullptr);
    for (int round = 0; round < 20; round++) {
        for (const std::string& n : cacheFilesIn(base)) remove((std::string(base) + "/" + n).c_str());
        pid_t kids[2];
        for (int k = 0; k < 2; k++) {
            kids[k] = fork();
            if (kids[k] == 0) {
                setenv("HAKIOS_METAL_CACHE", base, 1);
                unsetenv("HAKIOS_METAL_CACHE_SEED");
                std::string why;
                // (this process's own count of the directory is made at its first save: the files there at the start)
                auto s = compileStage(bc.data(), bc.size(), &why);
                _exit(s != nullptr && compileStats().saveFailed == 0 ? 0 : 1);
            }
        }
        for (pid_t k : kids) {
            int st = 0;
            waitpid(k, &st, 0);
            CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
        }
        const auto files = cacheFilesIn(base);
        CHECK_EQ(countSuffix(files, ".tmp"), size_t(0));
        CHECK_EQ(countSuffix(files, ".stage"), size_t(1));
        // the survivor loads: a new process-less read through the cache
        setenv("HAKIOS_METAL_CACHE", base, 1);
        unsetenv("HAKIOS_METAL_CACHE_SEED");
        CHECK(cachedStage(bc.data(), bc.size()) != nullptr);
    }
    unsetenv("HAKIOS_METAL_CACHE");
    removeCacheDir(base);
    (void)name;
}

// the temporary's name holds the pid; a symlink planted at it is not followed
TEST(a_symlink_planted_at_the_temporary_name_is_not_followed) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_flat_vs");
    CHECK(!bc.empty());
    char base[] = "/tmp/hakios-metal-link-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    chmod(base, 0700);
    const std::string victim = std::string(base) + ".victim";
    FILE* v = fopen(victim.c_str(), "w");
    CHECK(v != nullptr);
    if (v == nullptr) return;
    fputs("untouched", v);
    fclose(v);
    const std::string name = stageCacheFileName(bc.data(), bc.size(), {}, 0, nullptr);
    pid_t pid = fork();
    if (pid == 0) {
        // every temporary name this process (and its main thread) could use, as symlinks to the victim
        const std::string tmp = std::string(base) + name + "." + std::to_string(getpid()) + "." +
                                std::to_string(std::hash<std::thread::id>()(std::this_thread::get_id())) + ".tmp";
        if (symlink(victim.c_str(), tmp.c_str()) != 0) _exit(3);
        setenv("HAKIOS_METAL_CACHE", base, 1);
        unsetenv("HAKIOS_METAL_CACHE_SEED");
        std::string why;
        auto s = compileStage(bc.data(), bc.size(), &why);
        // the symlink is an EEXIST: unlinked and retried once, so the save may succeed -- never through the link
        _exit(s != nullptr ? 0 : 2);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    char got[32] = "";
    if (FILE* f = fopen(victim.c_str(), "r")) {
        if (fgets(got, sizeof(got), f) == nullptr) got[0] = 0;
        fclose(f);
    }
    CHECK(strcmp(got, "untouched") == 0);
    // (a planted link to a directory that cannot be entered: the open fails without following -- counted as failed)
    removeCacheDir(base);
    unlink(victim.c_str());
}

TEST(the_stage_cache_directory_is_bounded_and_an_unwritable_one_is_counted) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_flat_vs");
    CHECK(!bc.empty());
    char base[] = "/tmp/hakios-metal-full-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    chmod(base, 0700);
    // The counters are the child's own: a fork copies the ones the earlier tests of this process left, so each child
    // checks what its own save did. A stage bigger than three quarters of the limit (0 here) can never fit: it is refused,
    // and nothing in the directory is deleted for it.
    const std::string filler = std::string(base) + "/filler.stage";
    FILE* f = fopen(filler.c_str(), "wb");
    CHECK(f != nullptr);
    if (f == nullptr) return;
    CHECK(ftruncate(fileno(f), 1024 * 1024 - 8) == 0);
    fclose(f);
    pid_t pid = fork();
    if (pid == 0) {
        setenv("HAKIOS_METAL_CACHE", base, 1);
        unsetenv("HAKIOS_METAL_CACHE_SEED");
        setenv("HAKIOS_METAL_CACHE_MAX_MB", "0", 1);
        const uint64_t skipped = compileStats().skippedFull, written = compileStats().written, failed = compileStats().saveFailed;
        std::string why;
        auto s = compileStage(bc.data(), bc.size(), &why);
        _exit(s != nullptr && compileStats().skippedFull - skipped == 1 && compileStats().written - written == 0 &&
                      compileStats().saveFailed - failed == 0
                  ? 0
                  : 1);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    const auto files = cacheFilesIn(base);
    CHECK_EQ(files.size(), size_t(1));   // the filler alone: no stage, no partial file, no temporary
    // (root ignores the modes below: those parts are checked for another user only)
    if (geteuid() != 0) {
        // a full directory whose files cannot be deleted: refused and counted as full, the filler kept
        chmod(base, 0500);
        pid = fork();
        if (pid == 0) {
            setenv("HAKIOS_METAL_CACHE", base, 1);
            unsetenv("HAKIOS_METAL_CACHE_SEED");
            setenv("HAKIOS_METAL_CACHE_MAX_MB", "1", 1);
            const uint64_t skipped = compileStats().skippedFull, written = compileStats().written, failed = compileStats().saveFailed;
            std::string why;
            auto s = compileStage(bc.data(), bc.size(), &why);
            _exit(s != nullptr && compileStats().skippedFull - skipped == 1 && compileStats().written - written == 0 &&
                          compileStats().saveFailed - failed == 0
                      ? 0
                      : 1);
        }
        waitpid(pid, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
        CHECK_EQ(cacheFilesIn(base).size(), size_t(1));
        // an unwritable directory that has room: the save cannot open its file, counted as failed
        chmod(base, 0700);
        remove(filler.c_str());
        chmod(base, 0500);
        pid = fork();
        if (pid == 0) {
            setenv("HAKIOS_METAL_CACHE", base, 1);
            unsetenv("HAKIOS_METAL_CACHE_SEED");
            unsetenv("HAKIOS_METAL_CACHE_MAX_MB");
            const uint64_t failed = compileStats().saveFailed, written = compileStats().written;
            std::string why;
            auto s = compileStage(bc.data(), bc.size(), &why);
            _exit(s != nullptr && compileStats().saveFailed - failed == 1 && compileStats().written - written == 0 ? 0 : 1);
        }
        waitpid(pid, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
        chmod(base, 0700);
    }
    removeCacheDir(base);
}

// A stage file of the right length with 64 bytes zeroed in its middle (a panic during the write) is not taken: the stage
// compiles to the same words, and the new save replaces the file
TEST(a_damaged_stage_file_is_not_taken_and_is_replaced) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_flat_vs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    char base[] = "/tmp/hakios-metal-damaged-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    chmod(base, 0700);
    setenv("HAKIOS_METAL_CACHE", base, 1);
    unsetenv("HAKIOS_METAL_CACHE_SEED");
    std::string why;
    auto first = compileStage(bc.data(), bc.size(), &why);
    CHECK(first != nullptr);
    const auto files = cacheFilesIn(base);
    CHECK_EQ(files.size(), size_t(1));
    if (first != nullptr && files.size() == 1) {
        const std::string p = std::string(base) + "/" + files[0];
        FILE* f = fopen(p.c_str(), "r+b");
        CHECK(f != nullptr);
        if (f != nullptr) {
            fseek(f, 0, SEEK_END);
            const long n = ftell(f);
            fseek(f, n / 2, SEEK_SET);
            char was[64] = {};
            CHECK(fread(was, 1, sizeof(was), f) == sizeof(was));
            CHECK(std::any_of(was, was + sizeof(was), [](char c) { return c != 0; }));   // (zeroing changes something)
            fseek(f, n / 2, SEEK_SET);
            const char zeros[64] = {};
            CHECK(fwrite(zeros, 1, sizeof(zeros), f) == sizeof(zeros));
            fclose(f);
        }
        CHECK(cachedStage(bc.data(), bc.size()) == nullptr);   // not taken
        auto again = compileStage(bc.data(), bc.size(), &why);
        CHECK(again != nullptr && again->words == first->words);
        CHECK(cachedStage(bc.data(), bc.size()) != nullptr);   // replaced whole by the save
        CHECK_EQ(cacheFilesIn(base).size(), size_t(1));
    }
    unsetenv("HAKIOS_METAL_CACHE");
    removeCacheDir(base);
}

// A full directory (HAKIOS_METAL_CACHE_MAX_MB=1) loses its oldest stages, by mtime, until the new one fits under three quarters
// of the limit: the newer stage stays, and the new stage is saved
TEST(a_full_stage_directory_loses_its_oldest_files_and_takes_the_new_stage) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_flat_vs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    char base[] = "/tmp/hakios-metal-trim-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    chmod(base, 0700);
    const std::string oldest = std::string(base) + "/oldest.stage", newer = std::string(base) + "/newer.stage";
    const time_t now = time(nullptr);
    for (const auto& [path, ago] : {std::pair<std::string, time_t>{oldest, 100000}, std::pair<std::string, time_t>{newer, 1000}}) {
        FILE* f = fopen(path.c_str(), "wb");
        CHECK(f != nullptr);
        if (f == nullptr) continue;
        CHECK(ftruncate(fileno(f), 512 * 1024) == 0);
        fclose(f);
        const timeval when[2] = {{now - ago, 0}, {now - ago, 0}};
        CHECK(utimes(path.c_str(), when) == 0);
    }
    setenv("HAKIOS_METAL_CACHE", base, 1);
    setenv("HAKIOS_METAL_CACHE_MAX_MB", "1", 1);
    unsetenv("HAKIOS_METAL_CACHE_SEED");
    std::string why;
    CHECK(compileStage(bc.data(), bc.size(), &why) != nullptr);
    CHECK(access(oldest.c_str(), F_OK) != 0);   // gone
    CHECK(access(newer.c_str(), F_OK) == 0);
    CHECK_EQ(cacheFilesIn(base).size(), size_t(2));   // the newer stage and the new one
    CHECK(cachedStage(bc.data(), bc.size()) != nullptr);
    unsetenv("HAKIOS_METAL_CACHE_MAX_MB");
    unsetenv("HAKIOS_METAL_CACHE");
    removeCacheDir(base);
}

// the rule that a file of another owner or one others can write is not believed stays as it was
TEST(a_cached_stage_that_others_can_write_is_not_believed) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_flat_vs");
    CHECK(!bc.empty());
    char base[] = "/tmp/hakios-metal-believe-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    chmod(base, 0700);
    setenv("HAKIOS_METAL_CACHE", base, 1);
    unsetenv("HAKIOS_METAL_CACHE_SEED");
    std::string why;
    CHECK(compileStage(bc.data(), bc.size(), &why) != nullptr);
    const auto files = cacheFilesIn(base);
    CHECK_EQ(files.size(), size_t(1));
    if (files.size() == 1) {
        const std::string p = std::string(base) + "/" + files[0];
        CHECK(cachedStage(bc.data(), bc.size()) != nullptr);
        chmod(p.c_str(), 0666);
        CHECK(cachedStage(bc.data(), bc.size()) == nullptr);
        chmod(p.c_str(), 0620);
        CHECK(cachedStage(bc.data(), bc.size()) == nullptr);
    }
    unsetenv("HAKIOS_METAL_CACHE");
    removeCacheDir(base);
}

// ---- the file write itself (stageCacheWriteFile), which every build has ----

TEST(stage_cache_write_files_whole_and_the_temporary_names_the_process) {
    char base[] = "/tmp/hakios-metal-wf-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    chmod(base, 0700);
    const std::string path = std::string(base) + "/00112233445566778899aabbccddeeff.stage";
    const std::string data(5000, 'x');
    const uint64_t w0 = compileStats().written;
    CHECK(stageCacheWriteFile(path, data));
    CHECK_EQ(compileStats().written - w0, uint64_t(1));
    std::string got;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        char c[8192];
        for (size_t n; (n = fread(c, 1, sizeof(c), f)) > 0;) got.append(c, n);
        fclose(f);
    }
    CHECK(got == data);
    struct stat st;
    CHECK(stat(path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
    CHECK_EQ(countSuffix(cacheFilesIn(base), ".tmp"), size_t(0));
    removeCacheDir(base);
}

TEST(stage_cache_two_processes_writing_one_path_leave_one_whole_file) {
    char base[] = "/tmp/hakios-metal-wfrace-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    chmod(base, 0700);
    const std::string path = std::string(base) + "/ffeeddccbbaa99887766554433221100.stage";
    const std::string data(300000, 'y');
    for (int round = 0; round < 40; round++) {
        remove(path.c_str());
        pid_t kids[2];
        for (int k = 0; k < 2; k++) {
            kids[k] = fork();
            if (kids[k] == 0) {
                for (int i = 0; i < 5; i++) {
                    if (!stageCacheWriteFile(path, data)) _exit(1);
                }
                _exit(0);
            }
        }
        for (pid_t k : kids) {
            int st = 0;
            waitpid(k, &st, 0);
            CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
        }
        const auto files = cacheFilesIn(base);
        CHECK_EQ(files.size(), size_t(1));
        struct stat st;
        CHECK(stat(path.c_str(), &st) == 0 && size_t(st.st_size) == data.size());
    }
    removeCacheDir(base);
}

TEST(stage_cache_a_symlink_at_the_temporary_name_is_not_followed_and_the_directory_is_bounded) {
    char base[] = "/tmp/hakios-metal-wflink-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    chmod(base, 0700);
    const std::string victim = std::string(base) + ".victim";
    if (FILE* v = fopen(victim.c_str(), "w")) {
        fputs("untouched", v);
        fclose(v);
    }
    const std::string path = std::string(base) + "/aa.stage";
    const std::string tmp = path + "." + std::to_string(getpid()) + "." +
                            std::to_string(std::hash<std::thread::id>()(std::this_thread::get_id())) + ".tmp";
    CHECK(symlink(victim.c_str(), tmp.c_str()) == 0);
    CHECK(stageCacheWriteFile(path, "stage"));   // (EEXIST: the link is removed and the file made new, never opened through)
    char got[32] = "";
    if (FILE* f = fopen(victim.c_str(), "r")) {
        if (fgets(got, sizeof(got), f) == nullptr) got[0] = 0;
        fclose(f);
    }
    CHECK(strcmp(got, "untouched") == 0);
    // the bound: 1 MB, a directory holding 1 MB less 8 bytes
    const std::string full = std::string(base) + "/full";
    CHECK(mkdir(full.c_str(), 0700) == 0);
    if (FILE* f = fopen((full + "/filler.stage").c_str(), "wb")) {
        CHECK(ftruncate(fileno(f), 1024 * 1024 - 8) == 0);
        fclose(f);
    }
    setenv("HAKIOS_METAL_CACHE_MAX_MB", "1", 1);
    const uint64_t skipped0 = compileStats().skippedFull, w0 = compileStats().written;
    // (the full directory loses its oldest file, the filler, to make room: the stage is filed)
    CHECK(stageCacheWriteFile(full + "/bb.stage", std::string(100, 'z')));
    CHECK_EQ(compileStats().skippedFull - skipped0, uint64_t(0));
    CHECK_EQ(compileStats().written - w0, uint64_t(1));
    CHECK_EQ(cacheFilesIn(full).size(), size_t(1));
    // (a file that fits is filed; a path in a directory that is not there is a failure, counted)
    CHECK(stageCacheWriteFile(full + "/cc.stage", "1234"));
    const uint64_t failed0 = compileStats().saveFailed;
    CHECK(!stageCacheWriteFile(std::string(base) + "/nodir/dd.stage", "x"));
    CHECK_EQ(compileStats().saveFailed - failed0, uint64_t(1));
    unsetenv("HAKIOS_METAL_CACHE_MAX_MB");
    removeCacheDir(full);
    unlink(victim.c_str());
    removeCacheDir(base);
}

// boot-arg metal_f32 (HAKIOS_METAL_F32, read at each compile): 16-bit float and integer arithmetic is done at 32 bits, so a half
// precision ir3 codegen bug cannot be behind a visual fault. Off, the stage is what it always was.
namespace {
struct F32Build {
    std::shared_ptr<CompiledStage> stage;
    unsigned full = 0, half = 0;   // ir3's instructions writing full and half registers (a note of the compile)
    std::string f32Note;
};

F32Build buildWithF32(const std::vector<uint8_t>& bc, const char* mode, std::string* why) {
    F32Build r;
    if (mode != nullptr) setenv("HAKIOS_METAL_F32", mode, 1);
    std::string drop;
    while (takeCacheNote(&drop)) {}
    r.stage = compileStage(bc.data(), bc.size(), why);
    unsetenv("HAKIOS_METAL_F32");
    std::string note;
    while (takeCacheNote(&note)) {
        const size_t at = note.find(" instructions writing full registers, ");
        if (note.compare(0, 4, "ir3 ") == 0 && at != std::string::npos) {
            r.full = unsigned(strtoul(note.c_str() + note.rfind(' ', at - 1) + 1, nullptr, 10));
            r.half = unsigned(strtoul(note.c_str() + at + strlen(" instructions writing full registers, "), nullptr, 10));
        }
        if (note.compare(0, 4, "f32 ") == 0) r.f32Note = note;
    }
    return r;
}
}  // namespace

TEST(metal_f32_leaves_no_half_register_in_a_half_math_stage_and_off_changes_nothing) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("half_math_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    F32Build off1 = buildWithF32(bc, nullptr, &why);
    F32Build off2 = buildWithF32(bc, "0", &why);
    F32Build on = buildWithF32(bc, "1", &why);
    F32Build named = buildWithF32(bc, "2", &why);   // (the function's name is half_math_fs: not one of the chain's)
    CHECK(off1.stage != nullptr && off2.stage != nullptr && on.stage != nullptr && named.stage != nullptr);
    if (!off1.stage || !off2.stage || !on.stage || !named.stage) { std::printf("       half_math_fs: %s\n", why.c_str()); return; }
    std::printf("       half_math_fs: words off %zu, f32=1 %zu; writing half: off %u, f32=1 %u; %s\n", off1.stage->words.size(), on.stage->words.size(),
                off1.half, on.half, on.f32Note.c_str());
    CHECK(off1.half > 0u);   // the fixture does have half registers to lose
    CHECK_EQ(on.half, 0u);
    CHECK(on.f32Note.size() > 0u);
    CHECK(off1.f32Note.empty());
    // off: the same words, whether the variable is unset or 0
    CHECK(off1.stage->words == off2.stage->words);
    CHECK(off1.stage->words != on.stage->words);
    // mode 2: a stage whose name is not path_/filter_/accumulator_/primitive_image is untouched
    CHECK(named.stage->words == off1.stage->words);
    // mode 4 (the same names and uber_): the same untouched stage for a name that is in neither list
    F32Build named4 = buildWithF32(bc, "4", &why);
    CHECK(named4.stage != nullptr && named4.stage->words == off1.stage->words);
    // the output was half, now float written, converted by the target's format
    CHECK_EQ(on.stage->stage.colorHalf[0], uint8_t(0));
    CHECK_EQ(off1.stage->stage.colorHalf[0], uint8_t(1));
}

// The two RenderBox filter stages of the hero clock, from the chain's own bitcode (outside the repository: skipped when it is not there),
// compiled both ways; the word counts are printed for the record.
TEST(metal_f32_compiles_the_hero_clock_filter_stages_and_mode_2_takes_their_names) {
    if (!hasCompiler()) return;
    for (const char* name : {"filter_blur_fragment", "filter_distance_fragment", "path_interior_fragment", "path_distance_fragment", "accumulator_color_fragment"}) {
        const char* chain = std::getenv("CHAIN_DIR");
        const std::string path = std::string(chain ? chain : "chain") + "/" + name + ".air.bc";
        std::vector<uint8_t> bc;
        if (FILE* f = fopen(path.c_str(), "rb")) {
            uint8_t buffer[4096];
            size_t n;
            while ((n = fread(buffer, 1, sizeof buffer, f)) > 0) bc.insert(bc.end(), buffer, buffer + n);
            fclose(f);
        }
        if (bc.empty()) {
            std::printf("       (%s not there: skipped)\n", path.c_str());
            continue;
        }
        std::string why1, why2, why3;
        F32Build off = buildWithF32(bc, nullptr, &why1);
        F32Build on = buildWithF32(bc, "1", &why2);
        F32Build two = buildWithF32(bc, "2", &why3);
        if (off.stage == nullptr) { std::printf("       %s: refused off: %s\n", name, why1.c_str()); continue; }
        CHECK(on.stage != nullptr);
        CHECK(two.stage != nullptr);
        if (on.stage == nullptr || two.stage == nullptr) { std::printf("       %s: refused f32: %s / %s\n", name, why2.c_str(), why3.c_str()); continue; }
        std::printf("       %s: words off %zu, f32=1 %zu, f32=2 %zu; half writes off %u, f32=1 %u; %s\n", name, off.stage->words.size(), on.stage->words.size(),
                    two.stage->words.size(), off.half, on.half, on.f32Note.c_str());
        CHECK(two.stage->words == on.stage->words);   // all five names are in mode 2's list
    }
}

TEST(promote_const_scratch_to_ssa_eliminates_pvtmem_after_known_buffer_folding) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("scratch_fold_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    // Only flag (bytes 0..3) is folded to 0; idx (bytes 4..7) stays dynamic.
    const uint32_t data[4] = {0, 0, 0, 0};
    KnownBuffer known;
    known.binding = 0;
    known.bytes.assign(reinterpret_cast<const uint8_t*>(data), reinterpret_cast<const uint8_t*>(data) + 16);
    known.fold.assign(16, 0);
    known.fold[0] = known.fold[1] = known.fold[2] = known.fold[3] = 1;
    std::string why;
    auto st = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    CHECK(st != nullptr);
    if (st == nullptr) {
        std::printf("       scratch_fold_fs: %s\n", why.c_str());
        return;
    }
    CHECK_EQ(st->stage.k.pvtmemSize, 0u);
}
