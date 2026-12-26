// The per-draw encoding's heap traffic, and its output held fixed while that traffic is cut: a CoreAnimation-like
// sequence (several passes of many draws, four pipelines, constant ranges of every path, scissors and bindings changing,
// textures kept) is encoded in each of the three pass modes, and
//   - every word the command buffers submit is hashed: the hash is the one the encoder gave before its containers were
//     reused across draws, passes and buffers (reusing memory must not change a byte of what the GPU is told);
//   - the global operator new is counted (this test binary only: the replacement below), per draw in a steady state.
// SPDX-License-Identifier: MIT
#include <array>
#include <atomic>
#include <map>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <vector>

#include "hakios-metal/command.hpp"
#include "hakios-metal/fake_gpu.hpp"
#include "hakios-metal/render.hpp"
#include "hakios-metal/texture.hpp"
#include "fixtures/tri_attr_vs_air.hpp"
#include "fixtures/tri_color_fs_air.hpp"
#include "fixtures/tri_color_vs_air.hpp"
#include "fixtures/tri_flat_fs_air.hpp"
#include "fixtures/tri_flat_vs_air.hpp"
#include "fixtures/tri_tex_fs_air.hpp"
#include "test.hpp"

// (the replacements below pair malloc with free: a compiler that inlines a delete into a new it can see calls that a mismatch)
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif

static std::atomic<uint64_t> g_news{0};

void* operator new(size_t n) {
    g_news.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](size_t n) {
    g_news.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }

namespace {

using namespace hakios::metal;
namespace kernels = hakios::metal::kernels;

// the fake GPU behind a transport that hashes every run of words a submission names, as it is submitted
class HashingGpu : public Transport {
public:
    HashingGpu() : fake_(new FakeGpu()) {}
    FakeGpu* fake() { return fake_.get(); }
    uint64_t hash = 14695981039346656037ull;
    uint64_t words = 0;
    int call(uint32_t request, void* data, size_t size) override {
        if (request == kGemSubmit && size == sizeof(MsmGemSubmit)) {
            auto* s = static_cast<MsmGemSubmit*>(data);
            auto* bos = reinterpret_cast<const MsmSubmitBo*>(uintptr_t(s->bos));
            auto* cmds = reinterpret_cast<const MsmSubmitCmd*>(uintptr_t(s->cmds));
            for (uint32_t i = 0; i < s->nr_cmds; i++) {
                const std::vector<uint8_t> b = fake_->memory(bos[cmds[i].submit_idx].presumed + cmds[i].submit_offset, cmds[i].size);
                mix(cmds[i].size);
                for (uint8_t c : b) mix(c);
                words += cmds[i].size / 4;
            }
        }
        return fake_->call(request, data, size);
    }
    void* map(uint32_t handle, uint64_t size) override { return fake_->map(handle, size); }
    void unmap(uint32_t handle, void* address) override { fake_->unmap(handle, address); }
    int64_t nowNs() override { return fake_->nowNs(); }

private:
    void mix(uint64_t v) {
        hash = (hash ^ v) * 1099511628211ull;
    }
    std::unique_ptr<FakeGpu> fake_;
};

struct Run {
    uint64_t hash = 0, words = 0;
    double newsPerDraw = 0;   // operator new calls per draw, in the last (steady-state) command buffer
    uint32_t draws = 0;
};

Run encode(const char* mode, bool syn, int repeat = 1, bool binning = true, std::vector<FakeGpu::Draw>* log = nullptr, bool data = false) {
    auto h = std::make_unique<HashingGpu>();
    HashingGpu* hg = h.get();
    hg->fake()->drawLog = log;
    Gpu gpu(std::move(h));
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    Run run;
    if (!queue) { std::fprintf(stderr, "no queue: %s\n", why.c_str()); return run; }
    auto tex = [&](uint32_t w, uint32_t hh, uint32_t usage) {
        TextureDesc d;
        d.format = PixelFormat::kRGBA8Unorm;
        d.width = w; d.height = hh; d.usage = usage;
        return Texture::make(gpu, d, &why);
    };
    std::shared_ptr<Texture> targets[3];
    for (auto& t : targets) t = tex(828, 1792, kTextureUsageRenderTarget | kTextureUsageRead);
    std::vector<std::shared_ptr<Texture>> src;
    for (int i = 0; i < 8; i++) src.push_back(tex(64 + 32 * i, 64 + 16 * i, kTextureUsageRead));
    Sampler smp;
    if (!makeSampler(SamplerDesc{}, &smp, &why)) return run;
    auto vb = newBuffer(gpu, 1 << 16, &why);
    auto ub = newBuffer(gpu, 1 << 16, &why);
    auto sb = newBuffer(gpu, 4096, &why);   // (a range 64 bytes long at its last 48: the slow path's)
    if (!vb || !ub || !sb) return run;
    if (data) {
        // (DATA: every buffer word its own value, so a draw that kept another draw's constants loads different words)
        for (const auto& b : {vb, ub, sb}) {
            uint32_t* w = static_cast<uint32_t*>(b->contents());
            for (uint64_t i = 0; i < b->length() / 4; i++) w[i] = uint32_t(i * 2654435761u) ^ uint32_t(b->length());
        }
    }

    Program flat{kernels::tri_flat_vs_air, kernels::tri_flat_fs_air, Linkage{}, "tri_flat"};
    Program tx{kernels::tri_color_vs_air, kernels::tri_tex_fs_air, Linkage{}, "tri_tex"};
    Program attr{kernels::tri_attr_vs_air, kernels::tri_color_fs_air, Linkage{}, "tri_attr"};
    attr.vertexDescriptor.attributes[0] = VertexAttribute{VertexFormat::kFloat2, 0, 0};
    attr.vertexDescriptor.attributes[1] = VertexAttribute{VertexFormat::kUChar4Normalized, 8, 0};
    attr.vertexDescriptor.layouts[0] = VertexLayout{12, VertexStep::kPerVertex, 1};
    Program txBlend = tx;
    txBlend.blend = ColorBlend{true, 0, 0, 1, 7, 1, 7, 0xf};
    static uint32_t imm[128], immOwn[8][128];
    for (uint32_t i = 0; i < 128; i++) imm[i] = 0x3f800000u + i;
    for (uint32_t j = 0; j < 8; j++) for (uint32_t i = 0; i < 128; i++) immOwn[j][i] = 0x40000000u + (j << 12) + i;   // (DATA: each stage its own)
    if (syn) {
        uint32_t own = 0;
        for (Program* p : {&flat, &tx, &attr, &txBlend}) {
            for (Stage* s : {&p->vs, &p->fs}) {
                Kernel& k = s->k;
                k.immediates = data ? immOwn[own++] : imm;
                k.numImmediates = 128;
                k.immediatesOffsetVec4 = 0;
                k.constlen = std::max<uint32_t>(k.constlen, 64);
                k.uboRanges[0] = KernelUboRange{0, 36, 0, 64};
                k.numUboRanges = 1;
            }
        }
        // the vertex stage of two programs reads its range from the module's constant table instead of a buffer
        for (Program* p : {&flat, &txBlend}) {
            Kernel& k = p->vs.k;
            k.constantDataUbo = 1;
            k.constantDataOffset = 0;
            k.constantDataSize = 16;
            k.uboRanges[0] = KernelUboRange{0, 0, 0, 64};
        }
    }
    const uint64_t skew = syn ? 8 : 0;
    Program* progs[4] = {&flat, &tx, &attr, &txBlend};

    render::Options o;
    o.gmem = std::strcmp(mode, "sys") != 0;
    o.gmemBinning = binning;
    const int kBuffers = 5, kPasses = 3, kDraws = 30;
    uint64_t before = 0;
    for (int round = 0; round < kBuffers; round++) {
        auto cb = queue->commandBuffer();
        cb->setGmem(o.gmem);
        cb->setGmemMinDraws(std::strcmp(mode, "dual") == 0 ? 14 : 0);
        cb->setGmemBinning(binning);
        cb->setGmemTuned(true);
        // (the draws' own arguments built first: only what CommandBuffer::draw allocates is counted)
        struct Args { Program* p; Draw d; Bindings vsb, fsb; int pass; };
        std::vector<Args> args;
        for (int ps = 0; ps < kPasses; ps++) {
            for (int i = 0; i < kDraws; i++) {
                const int k = i + ps * 7;
                Program& p = *progs[(k / repeat) % 4];
                Args a{&p, Draw{}, Bindings{}, Bindings{}, ps};
                a.d.vertexCount = 6;
                a.d.viewport = Viewport{0, 0, 828, 1792, 0, 1};
                a.d.scissor = Scissor{uint32_t(k * 7 % 300), uint32_t(k * 13 % 900), 200 + uint32_t(k % 50), 100 + uint32_t(k % 70)};
                if (&p == &attr) a.vsb.buffers = {Binding{vb.get(), uint64_t(k % 16) * 256 + skew}};
                else a.vsb.buffers = {Binding{ub.get(), uint64_t(k % 16) * 256 + skew}, Binding{ub.get(), 4096 + skew}};
                a.fsb.buffers = {Binding{ub.get(), uint64_t(k % 8) * 256 + skew}};
                if (syn && k % 5 == 0) a.fsb.buffers = {Binding{sb.get(), 4096 - 48}};   // the slow read
                if (&p == &tx || &p == &txBlend) {
                    a.fsb.textures = {src[k % 8].get()};
                    a.fsb.samplers = {&smp};
                }
                args.push_back(std::move(a));
            }
        }
        RenderPass passes[kPasses];
        for (int ps = 0; ps < kPasses; ps++) {
            passes[ps].color0 = targets[(round + ps) % 3].get();
            passes[ps].load = ps == 1 ? LoadAction::kClear : LoadAction::kLoad;
        }
        uint64_t news = 0;
        for (Args& a : args) {
            before = g_news.load();
            const bool ok = cb->draw(*a.p, passes[a.pass], a.d, a.vsb, a.fsb, o);
            news += g_news.load() - before;
            if (!ok) {
                std::fprintf(stderr, "draw: %s\n", cb->error().c_str());
                return run;
            }
        }
        const uint32_t n = uint32_t(args.size());
        run.newsPerDraw = double(news) / n;
        run.draws = n;
        cb->commit();
        cb->waitUntilCompleted();
        if (cb->status() != CommandBuffer::kCompleted) {
            std::fprintf(stderr, "not completed: %s | %s\n", cb->error().c_str(), hg->fake()->stats().lastFault.c_str());
            return run;
        }
    }
    run.hash = hg->hash;
    run.words = hg->words;
    return run;
}

}  // namespace

// What the encoder wrote before the allocations were cut (38.7 operator new a draw in gmem then, 2.3 now) (hash of every submitted byte, and their count in words): the
// buffers' GPU addresses are in the words, so a change in what is allocated and in what order shows here as well.
TEST(alloc_the_command_stream_of_a_pass_sequence_is_unchanged) {
    struct Case { const char* mode; bool syn; uint64_t hash, words; };
    const Case cases[] = {
        {"gmem", false, 0x2b3cf060e56d89bdull, 148749}, {"sys", false, 0x5ba09661a6d28448ull, 122020}, {"dual", false, 0xffa732216b05884full, 103703},
        {"gmem", true, 0x61e859e1da8afd7dull, 259981},  {"sys", true, 0x2a404fa296231d18ull, 261060},  {"dual", true, 0xfb7e73ca36edd72cull, 150223},
    };
    for (const Case& c : cases) {
        const Run r = encode(c.mode, c.syn);
        std::printf("       alloc golden %s%s: {0x%llxull, %llu}, %.2f operator new a draw (%u draws in the last buffer)\n", c.mode, c.syn ? "+syn" : "",
                    (unsigned long long)r.hash, (unsigned long long)r.words, r.newsPerDraw, r.draws);
        CHECK(r.words != 0);
        // (38 and more before the encoder kept its containers across draws, passes and buffers; what is left is each pass's
        // diagnostics -- the profile's strings -- and the first buffers' growth)
        CHECK(r.newsPerDraw < 6.0);
        if (c.hash != 0) {
            CHECK_EQ(r.hash, c.hash);
            CHECK_EQ(r.words, c.words);
        }
    }
}

// The encoder's CPU cuts (render::sw: metal_bulk_append, metal_bind_scratch, metal_delta_memo) each leave the command stream as
// it was: the same pass sequence as above (3 passes of 30 draws over 4 programs, scissors, buffers and textures changing from
// draw to draw, five buffers so that the cross-pass memo of GroupCache::delta is hit in the later ones) encoded with one
// switch off, then all off, then all on, and the stream's hash and word count compared. (The golden above says the same of the
// default; this one says it of each switch against the old path, whatever the golden becomes.)
TEST(alloc_each_encoder_cpu_switch_leaves_the_command_stream_unchanged) {
    namespace sw = hakios::metal::render::sw;
    struct Flag { const char* name; bool* flag; };
    const Flag flags[] = {{"bulk_append", &sw::bulkAppend}, {"bind_scratch", &sw::bindScratch}, {"delta_memo", &sw::deltaMemo}, {"key_fast", &sw::keyFast}};
    constexpr int kFlags = int(sizeof flags / sizeof flags[0]);
    bool was[kFlags];
    for (int i = 0; i < kFlags; i++) was[i] = *flags[i].flag;
    for (const char* mode : {"gmem", "sys", "dual"}) {
        for (bool syn : {false, true}) {
            for (const Flag& f : flags) *f.flag = true;
            const Run on = encode(mode, syn);
            CHECK(on.words != 0);
            for (const Flag& one : flags) {
                *one.flag = false;
                const Run off = encode(mode, syn);
                std::printf("       %s%s with metal_%s=0: %llu words, as with it on: %s\n", mode, syn ? "+syn" : "", one.name, (unsigned long long)off.words,
                            off.hash == on.hash && off.words == on.words ? "yes" : "NO");
                CHECK_EQ(off.hash, on.hash);
                CHECK_EQ(off.words, on.words);
                *one.flag = true;
            }
            for (const Flag& f : flags) *f.flag = false;
            const Run none = encode(mode, syn);
            CHECK_EQ(none.hash, on.hash);
            CHECK_EQ(none.words, on.words);
        }
    }
    for (int i = 0; i < kFlags; i++) *flags[i].flag = was[i];
}

namespace {
// what a stage's constant memory holds after its loads, by vec4 (later loads over earlier ones; loads whose words were not read are left out)
std::map<uint32_t, std::array<uint32_t, 4>> constMemory(const std::vector<FakeGpu::ConstLoad>& loads) {
    std::map<uint32_t, std::array<uint32_t, 4>> m;
    for (const FakeGpu::ConstLoad& c : loads) {
        for (uint32_t u = 0; u < c.units && 4 * u + 3 < c.words.size(); u++) m[c.dstOffVec4 + u] = {c.words[4 * u], c.words[4 * u + 1], c.words[4 * u + 2], c.words[4 * u + 3]};
    }
    return m;
}
// every vec4 the draw loaded with the switch off holds the same words with it on (on may hold more: what the last draw of the program left)
bool sameConstants(const std::vector<FakeGpu::ConstLoad>& off, const std::vector<FakeGpu::ConstLoad>& on) {
    const auto a = constMemory(off), b = constMemory(on);
    for (const auto& [at, v] : a) {
        auto it = b.find(at);
        if (it == b.end() || it->second != v) return false;
    }
    return true;
}
}  // namespace

// DRAW-PLAN step 2 (metal_prog_sticky): a draw whose program is the last draw's in the same stream sends no invalidate, preload, immediates or
// unchanged UBO descriptors. The fake GPU keeps what a stage loaded until HLSQ_INVALIDATE_CMD drops it, so each draw must see the same
// program, constants, UBOs and textures as with the switch off, with no fault, in fewer words. Programs repeat 1 to 3 draws in a row, with
// and without binning (a binned pass keeps every draw whole), all three pass kinds, plain and synthetic (immediates, UBO ranges).
TEST(alloc_sticky_program_loads_leave_every_draw_the_same_state) {
    namespace sw = hakios::metal::render::sw;
    const bool was = sw::progSticky;
    for (const char* mode : {"gmem", "sys", "dual"}) {
        for (bool syn : {false, true}) {
            for (int repeat : {1, 3}) {
                for (bool binning : {true, false}) {
                    std::vector<FakeGpu::Draw> offLog, onLog;
                    sw::progSticky = false;
                    const Run off = encode(mode, syn, repeat, binning, &offLog, true);
                    sw::progSticky = true;
                    const Run on = encode(mode, syn, repeat, binning, &onLog, true);
                    CHECK(off.words != 0);
                    CHECK(on.words != 0);
                    CHECK_EQ(onLog.size(), offLog.size());
                    size_t bad = 0;
                    for (size_t i = 0; i < onLog.size() && i < offLog.size(); i++) {
                        const FakeGpu::Draw &a = offLog[i], &b = onLog[i];
                        const bool same = a.vsProgram == b.vsProgram && a.fsProgram == b.fsProgram && a.vsInstrlen == b.vsInstrlen && a.fsInstrlen == b.fsInstrlen &&
                                          a.vsConstlen == b.vsConstlen && a.fsConstlen == b.fsConstlen && a.vsUboWords == b.vsUboWords && a.fsUboWords == b.fsUboWords &&
                                          a.fsTextureCount == b.fsTextureCount && a.fsSamplerCount == b.fsSamplerCount && a.fsTexWords == b.fsTexWords &&
                                          a.vsTexWords == b.vsTexWords && a.gfxIbos == b.gfxIbos && sameConstants(a.vsConsts, b.vsConsts) && sameConstants(a.fsConsts, b.fsConsts);
                        if (!same && bad++ < 3) {
                            std::printf("         draw %zu: prog %d instr %d constlen %d ubos %d/%d tex %d vsC %d fsC %d ibo %d | offC %zu onC %zu\n", i,
                                        a.vsProgram == b.vsProgram && a.fsProgram == b.fsProgram, a.vsInstrlen == b.vsInstrlen && a.fsInstrlen == b.fsInstrlen,
                                        a.vsConstlen == b.vsConstlen && a.fsConstlen == b.fsConstlen, a.vsUboWords == b.vsUboWords, a.fsUboWords == b.fsUboWords,
                                        a.fsTexWords == b.fsTexWords && a.fsTextureCount == b.fsTextureCount, sameConstants(a.vsConsts, b.vsConsts),
                                        sameConstants(a.fsConsts, b.fsConsts), a.gfxIbos == b.gfxIbos, a.fsConsts.size(), b.fsConsts.size());
                        }
                    }
                    std::printf("       %s%s repeat %d%s: %llu words with metal_prog_sticky=0, %llu with it on; %zu draws, %zu differ\n", mode, syn ? "+syn" : "", repeat,
                                binning ? " binned" : "", (unsigned long long)off.words, (unsigned long long)on.words, onLog.size(), bad);
                    CHECK_EQ(bad, size_t(0));
                    CHECK(on.words <= off.words);
                    // (programs repeated and no binning in sys and gmem passes: the skip must happen; dual passes here are all GMEM-first)
                    if (repeat == 3 && !binning && std::strcmp(mode, "dual") != 0) CHECK(on.words < off.words);
                    if (repeat == 1 && binning) CHECK_EQ(on.hash, off.hash);   // (no program twice in a row: nothing to leave out)
                }
            }
        }
    }
    sw::progSticky = was;
}
