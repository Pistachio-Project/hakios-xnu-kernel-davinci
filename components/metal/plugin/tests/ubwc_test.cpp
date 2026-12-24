// Compressed render targets (TextureDesc::compressed with render-target usage: UBWC, Mesa's fdl6 layout) against the
// fake GPU, which keeps a UBWC image's pixels masked by their place and holds every register naming the image to the
// flag buffer its first writer named (fake_gpu.hpp says how). What is shown here: the 2D engine's copies in and out,
// a GMEM pass's loads and stores, a Clear in sysmem and in the tiles, draws into one and samples and framebuffer
// fetches of one, the flag buffer the driver clears at creation, and what such a texture refuses. Each against its
// linear twin's pixels, or a sentence. Without Mesa a compressed texture is refused at creation, and these say so.
//
// SPDX-License-Identifier: MIT
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "hakios-metal/a6xx.hpp"
#include "hakios-metal/command.hpp"
#include "hakios-metal/fake_gpu.hpp"
#include "hakios-metal/render.hpp"
#include "hakios-metal/texture.hpp"
#include "fixtures/tri_color_vs_air.hpp"
#include "fixtures/tri_fb_fs_air.hpp"
#include "fixtures/tri_flat_fs_air.hpp"
#include "fixtures/tri_flat_vs_air.hpp"
#include "fixtures/tri_mrt_fs_air.hpp"
#include "fixtures/tri_tex_fs_air.hpp"

#include "test.hpp"

using namespace hakios::metal;
namespace kernels = hakios::metal::kernels;

namespace {
struct Rig {
    Rig() {
        auto f = std::make_unique<FakeGpu>();
        fake = f.get();
        gpu = std::make_unique<Gpu>(std::move(f));
        std::string why;
        queue = CommandQueue::make(*gpu, &why);
    }
    FakeGpu* fake;
    std::unique_ptr<Gpu> gpu;
    std::shared_ptr<CommandQueue> queue;
};

bool noMesa(const std::string& why) { return why.find("this build has none") != std::string::npos; }

// a compressed render target, or nullptr in a build without Mesa (said once per test)
std::shared_ptr<Texture> compressed(Rig& r, uint32_t w, uint32_t h, PixelFormat f, std::string* why) {
    TextureDesc d;
    d.format = f;
    d.width = w;
    d.height = h;
    d.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    d.compressed = true;
    return Texture::make(*r.gpu, d, why);
}

std::shared_ptr<Texture> linear(Rig& r, uint32_t w, uint32_t h, PixelFormat f, uint32_t usage = kTextureUsageRenderTarget | kTextureUsageRead) {
    TextureDesc d;
    d.format = f;
    d.width = w;
    d.height = h;
    d.usage = usage;
    std::string why;
    auto t = Texture::make(*r.gpu, d, &why);
    CHECK(t != nullptr);
    return t;
}

// every pixel its own word: (y << 16 | x) ^ SALT, so that a pixel moved, swapped or masked shows
void fillCoords(Texture& t, uint32_t salt = 0) {
    std::vector<uint32_t> rows(uint64_t(t.width()) * t.height());
    for (uint32_t y = 0; y < t.height(); y++) {
        for (uint32_t x = 0; x < t.width(); x++) rows[uint64_t(y) * t.width() + x] = (y << 16 | x) ^ salt;
    }
    std::string why;
    CHECK(t.replace(0, 0, t.width(), t.height(), rows.data(), uint64_t(t.width()) * 4, &why));
}
uint32_t coordsWrong(const Texture& t, uint32_t salt = 0) {
    std::vector<uint32_t> rows(uint64_t(t.width()) * t.height());
    std::string why;
    if (!t.read(0, 0, t.width(), t.height(), rows.data(), uint64_t(t.width()) * 4, &why)) return ~0u;
    uint32_t wrong = 0;
    for (uint32_t y = 0; y < t.height(); y++) {
        for (uint32_t x = 0; x < t.width(); x++) wrong += rows[uint64_t(y) * t.width() + x] != ((y << 16 | x) ^ salt);
    }
    return wrong;
}

bool run(CommandBuffer& cb) {
    cb.commit();
    cb.waitUntilCompleted();
    return cb.status() == CommandBuffer::kCompleted;
}

render::BlitRect whole(const Texture& t) { return render::BlitRect{0, 0, t.width(), t.height()}; }

Program flatProgram() { return Program{kernels::tri_flat_vs_air, kernels::tri_flat_fs_air, Linkage{}, "tri_flat"}; }
Program texProgram() { return Program{kernels::tri_color_vs_air, kernels::tri_tex_fs_air, Linkage{}, "tri_tex"}; }
Program fbProgram() { return Program{kernels::tri_flat_vs_air, kernels::tri_fb_fs_air, Linkage{}, "tri_fb"}; }

Draw wholeDraw(uint32_t vertexCount, uint32_t w, uint32_t h) {
    Draw d;
    d.vertexCount = vertexCount;
    d.viewport = Viewport{0, 0, double(w), double(h), 0, 1};
    return d;
}

void lastFault(Rig& r) {
    if (r.fake->stats().faults != 0) std::printf("       fault: %s\n", r.fake->stats().lastFault.c_str());
}
}  // namespace

// The 2D engine's copy into a compressed target and back out of it gives the rows back, RGBA8 and BGRA8 (whose linear
// rows are WXYZ and whose tiles are WZYX: the engine reorders both ways), at sizes that are and are not whole UBWC
// blocks; and what the compressed texture's memory holds is not those rows (the model masks it, as compression would
// change it) -- so the rows surviving is the two copies' doing
TEST(a_compressed_target_gives_back_through_copies_what_was_copied_in) {
    for (const PixelFormat f : {PixelFormat::kRGBA8Unorm, PixelFormat::kBGRA8Unorm}) {
        for (const auto& [w, h] : {std::pair<uint32_t, uint32_t>{64, 64}, {301, 70}}) {
            Rig r;
            std::string why;
            auto c = compressed(r, w, h, f, &why);
            if (c == nullptr && noMesa(why)) {
                std::printf("       (no Mesa in this build: %s; not run)\n", why.c_str());
                return;
            }
            CHECK(c != nullptr);
            if (c == nullptr) return;
            CHECK(c->compressed() && c->contents() == nullptr && c->staging() == nullptr);
            auto a = linear(r, w, h, f), b = linear(r, w, h, f);
            fillCoords(*a);
            auto cb = r.queue->commandBuffer();
            CHECK(cb->blit(*a, 0, whole(*a), *c, 0, whole(*c), false));
            CHECK(cb->blit(*c, 0, whole(*c), *b, 0, whole(*b), false));
            CHECK(run(*cb));
            CHECK_EQ(r.fake->stats().faults, 0u);
            lastFault(r);
            CHECK_EQ(coordsWrong(*b), 0u);
            CHECK(r.fake->stats().ubwcCopies == 1 && r.fake->stats().ubwcReads == 1);
            // (the first row of the compressed texture's memory is not the first row of what went in)
            const std::vector<uint8_t> raw = r.fake->memory(c->gpuAddress(), uint64_t(w) * 4);
            std::vector<uint32_t> first(w);
            std::string rwhy;
            CHECK(a->read(0, 0, w, 1, first.data(), uint64_t(w) * 4, &rwhy));
            CHECK(raw.size() == uint64_t(w) * 4 && std::memcmp(raw.data(), first.data(), raw.size()) != 0);
        }
    }
}

// A GMEM pass over a compressed attachment loads each tile from the UBWC image and stores it back (the event blit told
// the layout and the flag buffer): what was copied in comes out after two draws the fake does not rasterize -- binned
// too (the binning pass first, each tile given its streams), as the phone runs CoreAnimation's passes. Its twin, the
// same pass without its loads (gmemLoad off), stores what GMEM held instead, and every pixel is wrong
TEST(a_gmem_pass_loads_and_stores_a_compressed_attachment) {
    for (const PixelFormat f : {PixelFormat::kRGBA8Unorm, PixelFormat::kBGRA8Unorm}) {
        for (const auto& [w, h, binned] : {std::tuple<uint32_t, uint32_t, bool>{301, 70, false}, {832, 1792, false}, {832, 1792, true}}) {
            for (int loads = 1; loads >= 0; loads--) {
                Rig r;
                std::string why;
                auto c = compressed(r, w, h, f, &why);
                if (c == nullptr && noMesa(why)) {
                    std::printf("       (no Mesa in this build: %s; not run)\n", why.c_str());
                    return;
                }
                CHECK(c != nullptr);
                if (c == nullptr) return;
                auto a = linear(r, w, h, f), b = linear(r, w, h, f);
                fillCoords(*a);
                RenderPass pass;
                pass.color0 = c.get();
                render::GmemPlan plan;
                CHECK(render::gmemPlan(pass, &plan, &why));
                render::Options o;
                o.gmemLoad = loads != 0;
                o.gmemBinning = binned;
                auto cb = r.queue->commandBuffer();
                CHECK(cb->blit(*a, 0, whole(*a), *c, 0, whole(*c), false));
                CHECK(cb->draw(flatProgram(), pass, wholeDraw(3, w, h), Bindings{}, Bindings{}, o));
                CHECK(cb->draw(flatProgram(), pass, wholeDraw(3, w, h), Bindings{}, Bindings{}, o));
                CHECK(cb->blit(*c, 0, whole(*c), *b, 0, whole(*b), false));
                CHECK(run(*cb));
                const auto s = r.fake->stats();
                CHECK_EQ(s.faults, 0u);
                lastFault(r);
                CHECK_EQ(cb->counts().gmemPasses, 1u);
                CHECK_EQ(cb->counts().binnedPasses, binned ? 1u : 0u);
                CHECK_EQ(s.ubwcLoads, loads ? plan.tiles() : 0u);
                CHECK_EQ(s.ubwcStores, plan.tiles());
                CHECK_EQ(s.ubwcDraws, 2 * plan.tiles());
                CHECK_EQ(coordsWrong(*b), loads ? 0u : w * h);
            }
        }
    }
}

// A Clear of a compressed target: in sysmem the 2D engine's fill through the flag buffer, in the tiles the event blit's
// clear and the store; either way the pixels copied out are the linear twin's, byte for byte, the draw over a corner
// notwithstanding
TEST(a_clear_of_a_compressed_target_comes_out_as_a_linear_ones) {
    for (const PixelFormat f : {PixelFormat::kRGBA8Unorm, PixelFormat::kBGRA8Unorm}) {
        for (int gm = 0; gm < 2; gm++) {
            std::vector<uint32_t> got[2];
            for (int comp = 0; comp < 2; comp++) {
                Rig r;
                std::string why;
                std::shared_ptr<Texture> t = comp ? compressed(r, 100, 37, f, &why) : linear(r, 100, 37, f);
                if (t == nullptr && noMesa(why)) {
                    std::printf("       (no Mesa in this build: %s; not run)\n", why.c_str());
                    return;
                }
                CHECK(t != nullptr);
                if (t == nullptr) return;
                auto b = linear(r, 100, 37, f);
                fillCoords(*b, 0x5a5a5a5a);
                RenderPass pass;
                pass.color0 = t.get();
                pass.load = LoadAction::kClear;
                const double colour[4] = {0.25, 0.5, 0.75, 0.6};
                for (int k = 0; k < 4; k++) pass.clearColor[k] = colour[k];
                render::Options o;
                o.gmem = gm != 0;
                Draw d = wholeDraw(3, 100, 37);
                d.viewport = Viewport{40, 10, 30, 12, 0, 1};
                auto cb = r.queue->commandBuffer();
                CHECK(cb->draw(flatProgram(), pass, d, Bindings{}, Bindings{}, o));
                CHECK(cb->blit(*t, 0, whole(*t), *b, 0, whole(*b), false));
                CHECK(run(*cb));
                CHECK_EQ(r.fake->stats().faults, 0u);
                lastFault(r);
                if (comp) {
                    CHECK_EQ(r.fake->stats().ubwcFills, gm ? 0u : 1u);
                    CHECK(gm ? r.fake->stats().tileClears != 0 && r.fake->stats().ubwcStores != 0 : r.fake->stats().tiles == 0);
                }
                got[comp].resize(100 * 37);
                CHECK(b->read(0, 0, 100, 37, got[comp].data(), 400, &why));
            }
            CHECK(got[0] == got[1]);
            CHECK(got[0][0] != ((0u << 16 | 0u) ^ 0x5a5a5a5au));   // (cleared, not what the copy's destination held)
        }
    }
}

// Draws into a compressed target in sysmem and in the tiles (RB_MRT TILE6_3 and WZYX whatever the format's own swap,
// its flag buffer on in FLAG_MRTS), a draw that samples it after, and a draw that reads it through framebuffer fetch
// in sysmem (the attachment's UBWC view: linear rows over it would read noise, and the fake faults on them) and in the
// tiles (its bin in GMEM, as for any attachment)
TEST(a_compressed_target_is_drawn_into_sampled_and_fetched) {
    using namespace a6xx;
    for (const PixelFormat f : {PixelFormat::kRGBA8Unorm, PixelFormat::kBGRA8Unorm}) {
        for (int gm = 0; gm < 2; gm++) {
            Rig r;
            std::string why;
            auto c = compressed(r, 128, 96, f, &why);
            if (c == nullptr && noMesa(why)) {
                std::printf("       (no Mesa in this build: %s; not run)\n", why.c_str());
                return;
            }
            CHECK(c != nullptr);
            if (c == nullptr) return;
            auto out = linear(r, 128, 96, PixelFormat::kRGBA8Unorm);
            render::Options o;
            o.gmem = gm != 0;
            RenderPass pass;
            pass.color0 = c.get();
            pass.load = LoadAction::kClear;
            {
                // (a Clear and a draw, then a draw that loads, which joins the pass: a second draw asking for a Clear
                // would open a pass of its own)
                RenderPass loads = pass;
                loads.load = LoadAction::kLoad;
                auto cb = r.queue->commandBuffer();
                CHECK(cb->draw(flatProgram(), pass, wholeDraw(3, 128, 96), Bindings{}, Bindings{}, o));
                CHECK(cb->draw(flatProgram(), loads, wholeDraw(3, 128, 96), Bindings{}, Bindings{}, o));
                CHECK(run(*cb));
                CHECK_EQ(cb->counts().gmemPasses, gm ? 1u : 0u);
            }
            const auto drawn = r.fake->stats().lastDraw;
            CHECK_EQ(drawn.mrtTileMode, uint32_t(TILE6_3));
            CHECK_EQ(drawn.mrtSwap, uint32_t(WZYX));
            CHECK(r.fake->stats().ubwcDraws != 0);
            {
                Sampler smp;
                CHECK(makeSampler(SamplerDesc{}, &smp, &why));
                Bindings fsb;
                fsb.textures = {c.get()};
                fsb.samplers = {&smp};
                RenderPass into;
                into.color0 = out.get();
                render::Options sys;
                sys.gmem = false;   // (one draw, one sample of it read: a tile would read it once a tile)
                auto cb = r.queue->commandBuffer();
                CHECK(cb->draw(texProgram(), into, wholeDraw(6, 128, 96), Bindings{}, fsb, sys));
                CHECK(run(*cb));
                CHECK_EQ(r.fake->stats().ubwcSamples, 1u);
            }
            {
                RenderPass again;
                again.color0 = c.get();
                const uint32_t samples = r.fake->stats().ubwcSamples;
                auto cb = r.queue->commandBuffer();
                CHECK(cb->draw(fbProgram(), again, wholeDraw(6, 128, 96), Bindings{}, Bindings{}, o));
                CHECK(cb->draw(fbProgram(), again, wholeDraw(6, 128, 96), Bindings{}, Bindings{}, o));
                CHECK(run(*cb));
                CHECK_EQ(cb->counts().gmemPasses, gm ? 1u : 0u);
                // (in sysmem each fetch reads the UBWC view; in a tile the bin, which is no texture of memory)
                CHECK_EQ(r.fake->stats().ubwcSamples - samples, gm ? 0u : 2u);
            }
            CHECK_EQ(r.fake->stats().faults, 0u);
            lastFault(r);
        }
    }
}

// A pass of a linear attachment and a compressed one (the screen beside an offscreen target), the FS writing both: each
// slot's own words -- FLAG_MRTS for the compressed one's bit alone, the linear one's load and store linear -- in the
// tiles and in sysmem; what both held comes back where the draws (which the fake does not rasterize) leave it
TEST(a_pass_draws_into_a_linear_and_a_compressed_attachment_together) {
    using namespace a6xx;
    const Program mrt{kernels::tri_flat_vs_air, kernels::tri_mrt_fs_air, Linkage{}, "tri_mrt"};
    for (int gm = 0; gm < 2; gm++) {
        for (int first = 0; first < 2; first++) {
            Rig r;
            std::string why;
            auto c = compressed(r, 320, 200, PixelFormat::kBGRA8Unorm, &why);
            if (c == nullptr && noMesa(why)) {
                std::printf("       (no Mesa in this build: %s; not run)\n", why.c_str());
                return;
            }
            CHECK(c != nullptr);
            if (c == nullptr) return;
            auto l = linear(r, 320, 200, PixelFormat::kBGRA8Unorm), a = linear(r, 320, 200, PixelFormat::kBGRA8Unorm),
                 b = linear(r, 320, 200, PixelFormat::kBGRA8Unorm);
            fillCoords(*l, 0x80000000u);
            fillCoords(*a);
            RenderPass pass;
            pass.color0 = first ? c.get() : l.get();
            pass.more[0].texture = first ? l.get() : c.get();
            pass.more[0].load = LoadAction::kLoad;
            render::Options o;
            o.gmem = gm != 0;
            auto cb = r.queue->commandBuffer();
            CHECK(cb->blit(*a, 0, whole(*a), *c, 0, whole(*c), false));
            CHECK(cb->draw(mrt, pass, wholeDraw(3, 320, 200), Bindings{}, Bindings{}, o));
            CHECK(cb->draw(mrt, pass, wholeDraw(3, 320, 200), Bindings{}, Bindings{}, o));
            CHECK(cb->blit(*c, 0, whole(*c), *b, 0, whole(*b), false));
            CHECK(run(*cb));
            CHECK_EQ(r.fake->stats().faults, 0u);
            lastFault(r);
            CHECK_EQ(cb->counts().gmemPasses, gm ? 1u : 0u);
            const auto d = r.fake->stats().lastDraw;
            CHECK(d.mrtCount == 2 && d.mrtBases[first ? 0 : 1] == c->gpuAddress() && d.mrtBases[first ? 1 : 0] == l->gpuAddress());
            CHECK_EQ(coordsWrong(*b), 0u);
            CHECK_EQ(coordsWrong(*l, 0x80000000u), 0u);
        }
    }
}

// A multisample attachment resolved into a compressed texture (the 2D engine's average, written through the flag
// buffer) comes out as its resolve into linear rows does: a Clear of every sample, then four different samples in one
// pixel, whose mean only the resolve makes
TEST(a_multisample_attachment_resolves_into_a_compressed_texture) {
    Rig r;
    std::string why;
    auto c = compressed(r, 64, 64, PixelFormat::kRGBA8Unorm, &why);
    if (c == nullptr && noMesa(why)) {
        std::printf("       (no Mesa in this build: %s; not run)\n", why.c_str());
        return;
    }
    CHECK(c != nullptr);
    if (c == nullptr) return;
    TextureDesc md;
    md.type = TextureType::k2DMultisample;
    md.samples = 4;
    md.width = md.height = 64;
    md.usage = kTextureUsageRenderTarget;
    auto ms = Texture::make(*r.gpu, md, &why);
    CHECK(ms != nullptr);
    if (ms == nullptr) return;
    auto direct = linear(r, 64, 64, PixelFormat::kRGBA8Unorm), out = linear(r, 64, 64, PixelFormat::kRGBA8Unorm);
    RenderPass pass;
    pass.color0 = ms.get();
    pass.load = LoadAction::kClear;
    const double colour[4] = {0.25, 0.5, 0.75, 1.0};
    for (int i = 0; i < 4; i++) pass.clearColor[i] = colour[i];
    {
        auto cb = r.queue->commandBuffer();
        CHECK(cb->clear(pass));
        CHECK(run(*cb));
    }
    auto* raw = static_cast<uint8_t*>(ms->buffer()->contents()) + 5 * ms->bytesPerRow() + 3 * 16;
    const uint8_t samples[4][4] = {{0, 0, 0, 0}, {100, 0, 0, 255}, {200, 4, 0, 255}, {101, 0, 3, 255}};
    memcpy(raw, samples, 16);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->blit(*ms, 0, whole(*ms), *direct, 0, whole(*direct), false));
    CHECK(cb->blit(*ms, 0, whole(*ms), *c, 0, whole(*c), false));
    CHECK(cb->blit(*c, 0, whole(*c), *out, 0, whole(*out), false));
    CHECK(run(*cb));
    CHECK_EQ(r.fake->stats().faults, 0u);
    lastFault(r);
    std::vector<uint32_t> a(64 * 64), b(64 * 64);
    CHECK(direct->read(0, 0, 64, 64, a.data(), 256, &why) && out->read(0, 0, 64, 64, b.data(), 256, &why));
    CHECK(a == b);
    const uint8_t want[4] = {100, 1, 1, 191};   // (as render_test's resolve: the mean of the four, rounded)
    CHECK(std::memcmp(&b[5 * 64 + 3], want, 4) == 0);
    CHECK(r.fake->stats().ubwcCopies == 1 && r.fake->stats().ubwcReads == 1);
}

// The flag buffer is cleared when the texture is made: over memory that held something else (the fake's next buffer
// dirtied, as a kernel's recycled one may be), the flags read zero and the data does not, and the first copy into it
// finds the flag buffer as freedreno leaves one (the fake faults on any other)
TEST(a_compressed_target_is_made_with_its_flag_buffer_cleared) {
    Rig r;
    r.fake->dirtyNextBuffers(1);
    std::string why;
    auto c = compressed(r, 301, 70, PixelFormat::kBGRA8Unorm, &why);
    if (c == nullptr && noMesa(why)) {
        std::printf("       (no Mesa in this build: %s; not run)\n", why.c_str());
        return;
    }
    CHECK(c != nullptr);
    if (c == nullptr) return;
    const uint64_t start = c->buffer()->gpuAddress(), data = c->gpuAddress();
    CHECK(c->flagAddress() == start && data > start);
    const std::vector<uint8_t> flags = r.fake->memory(start, data - start), rows = r.fake->memory(data, 64);
    bool zero = !flags.empty(), dirty = !rows.empty();
    for (uint8_t b : flags) zero = zero && b == 0;
    for (uint8_t b : rows) dirty = dirty && b == 0xcd;
    CHECK(zero && dirty);
    auto a = linear(r, 301, 70, PixelFormat::kBGRA8Unorm), b = linear(r, 301, 70, PixelFormat::kBGRA8Unorm);
    fillCoords(*a);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->blit(*a, 0, whole(*a), *c, 0, whole(*c), false));
    CHECK(cb->blit(*c, 0, whole(*c), *b, 0, whole(*b), false));
    CHECK(run(*cb));
    CHECK_EQ(r.fake->stats().faults, 0u);
    lastFault(r);
    CHECK_EQ(coordsWrong(*b), 0u);
}

// What a compressed render target is not: rows for this processor (replace, read and contents refuse, by name), a
// view in another format or of part of it, a texture a kernel stores into, the source or the destination of a scaled,
// filtered or offset-level copy. Its whole self as a view, and a swizzled view, stay compressed
TEST(a_compressed_target_refuses_what_its_layout_cannot_serve) {
    Rig r;
    std::string why;
    auto c = compressed(r, 128, 64, PixelFormat::kRGBA8Unorm, &why);
    if (c == nullptr && noMesa(why)) {
        std::printf("       (no Mesa in this build: %s; not run)\n", why.c_str());
        return;
    }
    CHECK(c != nullptr);
    if (c == nullptr) return;
    std::vector<uint32_t> rows(128 * 64);
    CHECK(!c->replace(0, 0, 128, 64, rows.data(), 512, &why) && why.find("a compressed render target") != std::string::npos);
    why.clear();
    CHECK(!c->read(0, 0, 128, 64, rows.data(), 512, &why) && why.find("a compressed render target") != std::string::npos);
    CHECK(c->contents() == nullptr);
    auto same = Texture::view(c, PixelFormat::kRGBA8Unorm, TextureType::k2D, 0, 1, 0, 1, &why);
    CHECK(same != nullptr && same->compressed() && same->flagAddress() == c->flagAddress() && same->gpuAddress() == c->gpuAddress());
    why.clear();
    CHECK(Texture::view(c, PixelFormat::kBGRA8Unorm, TextureType::k2D, 0, 1, 0, 1, &why) == nullptr && why.find("compressed") != std::string::npos);
    // (its sRGB pair: the same tiles and flags, read with the sRGB conversion)
    auto srgb = Texture::view(c, PixelFormat::kRGBA8UnormSrgb, TextureType::k2D, 0, 1, 0, 1, &why);
    CHECK(srgb != nullptr && srgb->compressed() && srgb->info().srgb);
    if (srgb != nullptr) {
        const a6xx::TexConst d = srgb->sampledDescriptor(), e = c->sampledDescriptor();
        CHECK(d.dword[0] == (e.dword[0] | a6xx::A6XX_TEX_CONST_0_SRGB) && d.dword[3] == e.dword[3] && d.dword[7] == e.dword[7] && d.dword[10] == e.dword[10]);
    }
    const uint8_t swz[4] = {4, 3, 2, 5};
    auto swizzled = Texture::swizzled(c, swz, &why);
    CHECK(swizzled != nullptr && swizzled->compressed());
    if (swizzled != nullptr) {
        // (the descriptor of a swizzled view reads the same UBWC image: tile mode, flag bit and flag buffer)
        const a6xx::TexConst d = swizzled->sampledDescriptor(), e = c->sampledDescriptor();
        CHECK(d.dword[3] == e.dword[3] && d.dword[7] == e.dword[7] && d.dword[10] == e.dword[10] && d.dword[0] != e.dword[0]);
    }
    {
        TextureDesc d;
        d.format = PixelFormat::kRGBA8Unorm;
        d.width = 128;
        d.height = 64;
        d.usage = kTextureUsageRenderTarget | kTextureUsageRead | kTextureUsageWrite;
        d.compressed = true;
        why.clear();
        CHECK(Texture::make(*r.gpu, d, &why) == nullptr && why.find("shader-write") != std::string::npos);
    }
    auto l = linear(r, 128, 64, PixelFormat::kRGBA8Unorm);
    auto half = linear(r, 64, 32, PixelFormat::kRGBA8Unorm);
    for (const auto& [from, to, linearFilter] :
         {std::tuple<const Texture*, const Texture*, bool>{c.get(), half.get(), false}, {half.get(), c.get(), false}, {c.get(), l.get(), true}}) {
        auto cb = r.queue->commandBuffer();
        const render::BlitRect s{0, 0, from->width(), from->height()}, d{0, 0, to->width(), to->height()};
        CHECK(!cb->blit(*from, 0, s, *to, 0, d, linearFilter));
        CHECK(cb->error().find("compressed texture") != std::string::npos);
    }
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// The screen's own UBWC surface (fb_ubwc: the kernel's compressed fields, contract.md section 2). Its pixels are the GPU's, in Mesa's
// layout for the surface's size, and its flag plane lies past them: a UBWC render target when the kernel's numbers are Mesa's, refused
// when they are not. Kept apart from the 2D and GMEM tests above: these wrap a kernel surface, not a texture of the driver's own.
namespace {
constexpr uint32_t kScreenBGRA = 0x42475241u;   // 'BGRA'

// the kernel's numbers for a BGRA8 surface W x H, computed as contract.md's table does (pitch 256-aligned, rows to 16; the flag plane's
// pitch 64-aligned over ceil(w/16), its rows to 16 over ceil(h/4), both page aligned), independently of Mesa's fdl6_layout
struct Screen {
    uint32_t pitch, flagOffset, flagPitch;
    uint64_t size;
};
Screen screenNumbers(uint32_t w, uint32_t h) {
    const uint32_t pitch = uint32_t((uint64_t(w) * 4 + 255) / 256 * 256);
    const uint64_t layer = (uint64_t(pitch) * ((h + 15u) / 16 * 16) + 4095) / 4096 * 4096;
    const uint32_t flagPitch = uint32_t(((w + 15u) / 16 + 63) / 64 * 64);
    const uint64_t flagRows = ((h + 3u) / 4 + 15) / 16 * 16;
    const uint64_t flag = (uint64_t(flagPitch) * flagRows + 4095) / 4096 * 4096;
    return Screen{pitch, uint32_t(layer), flagPitch, layer + flag};
}

// the surface wrapped as a texture of the given usage, nullptr with why
std::shared_ptr<Texture> screen(Rig& r, uint32_t id, uint32_t w, uint32_t h, uint32_t usage, std::string* why,
                                PixelFormat format = PixelFormat::kBGRA8Unorm, uint32_t mips = 1) {
    TextureDesc d;
    d.format = format;
    d.width = w;
    d.height = h;
    d.usage = usage;
    d.mipLevels = mips;
    return Texture::wrapSurface(*r.gpu, id, d, why);
}
}  // namespace

// The kernel's numbers for 128 x 96, 828 x 1792 and 1080 x 2340 are Mesa's layout: the surface is accepted as a UBWC target whose flag
// plane is where the kernel put it, its rows are not CPU rows, and replace and read refuse it
TEST(a_screen_surface_with_the_kernels_compressed_fields_is_a_ubwc_target) {
    for (const auto& [w, h] : {std::pair<uint32_t, uint32_t>{128, 96}, {828, 1792}, {1080, 2340}}) {
        Rig r;
        const Screen s = screenNumbers(w, h);
        r.fake->addCompressedSurface(7, w, h, kScreenBGRA, s.pitch, 0, s.flagOffset, s.flagPitch, s.size);
        std::string why;
        auto t = screen(r, 7, w, h, kTextureUsageRenderTarget | kTextureUsageRead, &why);
        if (t == nullptr && noMesa(why)) {
            std::printf("       (no Mesa in this build: %s; not run)\n", why.c_str());
            return;
        }
        CHECK(t != nullptr);
        if (t == nullptr) return;
        CHECK(t->compressed() && t->surface() == 7 && t->contents() == nullptr && t->staging() == nullptr);
        CHECK_EQ(uint64_t(t->bytesPerRow()), uint64_t(s.pitch));
        CHECK_EQ(t->flagAddress(), t->buffer()->gpuAddress() + s.flagOffset);
        CHECK_EQ(t->flagPitch(), s.flagPitch);
        CHECK_EQ(t->buffer()->length(), s.size);
        uint32_t px = 0;
        CHECK(!t->replace(0, 0, 1, 1, &px, 4, &why));
        CHECK(!t->read(0, 0, 1, 1, &px, 4, &why));
        CHECK(why.find("compressed render target") != std::string::npos);
    }
}

// A surface whose numbers are not Mesa's for its size is refused, each field on its own and the buffer too short; so is every usage and
// format the compressed surface does not serve (a sampled-only or written one, another size, another format, several levels); and the
// one good surface beside them is accepted, so the refusals are the numbers' doing
TEST(a_screen_surface_whose_numbers_or_usage_differ_from_mesas_is_refused) {
    Rig r;
    const uint32_t w = 828, h = 1792;
    const Screen s = screenNumbers(w, h);
    std::string why;
    r.fake->addCompressedSurface(7, w, h, kScreenBGRA, s.pitch, 0, s.flagOffset, s.flagPitch, s.size);
    auto good = screen(r, 7, w, h, kTextureUsageRenderTarget | kTextureUsageRead, &why);
    if (good == nullptr && noMesa(why)) {
        std::printf("       (no Mesa in this build: %s; not run)\n", why.c_str());
        return;
    }
    CHECK(good != nullptr);
    good.reset();
    struct Numbers { const char* what; uint32_t offset, rowBytes, flagOffset, flagPitch; uint64_t size; };
    const Numbers bad[] = {
        {"a flag pitch twice Mesa's", 0, s.pitch, s.flagOffset, 2 * s.flagPitch, s.size},
        {"a flag plane a page past Mesa's", 0, s.pitch, s.flagOffset + 4096, s.flagPitch, s.size},
        {"pixel rows wider than Mesa's", 0, s.pitch + 256, s.flagOffset, s.flagPitch, s.size},
        {"a buffer a page short of the layout", 0, s.pitch, s.flagOffset, s.flagPitch, s.size - 4096},
        {"pixels not page aligned", 64, s.pitch, s.flagOffset, s.flagPitch, s.size + 64},
    };
    uint32_t id = 20;
    for (const Numbers& b : bad) {
        r.fake->addCompressedSurface(id, w, h, kScreenBGRA, b.rowBytes, b.offset, b.flagOffset, b.flagPitch, b.size);
        std::string refusal;
        CHECK(screen(r, id, w, h, kTextureUsageRenderTarget | kTextureUsageRead, &refusal) == nullptr);
        CHECK(refusal.find("compressed") != std::string::npos);
        id++;
    }
    r.fake->addCompressedSurface(id, w, h, kScreenBGRA, s.pitch, 0, s.flagOffset, s.flagPitch, s.size);
    const uint32_t rt = kTextureUsageRenderTarget | kTextureUsageRead;
    CHECK(screen(r, id, w, h, kTextureUsageRead, &why) == nullptr);   // not a render target: its rows could not be drawn
    CHECK(screen(r, id, w - 4, h, rt, &why) == nullptr);   // a texture of another size
    CHECK(screen(r, id, w, h, rt, &why, PixelFormat::kRGBA8Unorm) == nullptr && why.find("compressed") != std::string::npos);   // another format's bytes
    CHECK(screen(r, id, w, h, rt, &why, PixelFormat::kBGRA8Unorm, 2) == nullptr);   // two levels
    CHECK(screen(r, id, w, h, rt, &why) != nullptr);   // the same surface as it was, now accepted
    // a texture asked with shader write (CoreAnimation's Unknown usage) is served with that bit dropped, not refused: a kernel's store goes
    // through the linear twin (compute.cpp), and the texture is still the compressed target
    auto written = screen(r, id, w, h, rt | kTextureUsageWrite, &why);
    CHECK(written != nullptr && written->compressed() && (written->usage() & kTextureUsageWrite) == 0 && written->surface() == id);
}

// The kernel's compressed fields reach the client only in a request that asks for them: a 56-byte request gets compressed, flagOffset
// and flagPitch for the screen surface (and zeros for a linear one); a kernel before fb_ubwc answers the 40 bytes, which say nothing of them
TEST(a_kernel_publishes_the_compressed_fields_to_a_request_that_has_them) {
    const uint32_t w = 828, h = 1792;
    const Screen s = screenNumbers(w, h);
    {
        Rig r;
        r.fake->addCompressedSurface(7, w, h, kScreenBGRA, s.pitch, 0, s.flagOffset, s.flagPitch, s.size);
        r.fake->addSurface(8, 64, 64, 256, kScreenBGRA);
        SurfaceInfo si{}, plain{};
        int err = -1;
        auto a = r.gpu->surfaceBo(7, &si, &err);
        CHECK(a != nullptr && err == 0);
        if (a == nullptr) return;
        CHECK(si.compressed && si.width == w && si.height == h && si.rowBytes == s.pitch && si.size == s.size);
        CHECK_EQ(si.flagOffset, s.flagOffset);
        CHECK_EQ(si.flagPitch, s.flagPitch);
        auto b = r.gpu->surfaceBo(8, &plain, &err);
        CHECK(b != nullptr && err == 0);
        CHECK(!plain.compressed && plain.flagOffset == 0 && plain.flagPitch == 0);
    }
    {
        Rig r;
        r.fake->oldHakiosSurface = true;   // a kernel before fb_ubwc: the 56 bytes are refused, the 40 before its fields answered
        r.fake->addCompressedSurface(7, w, h, kScreenBGRA, s.pitch, 0, s.flagOffset, s.flagPitch, s.size);
        SurfaceInfo si{};
        int err = -1;
        auto a = r.gpu->surfaceBo(7, &si, &err);
        CHECK(a != nullptr && err == 0);
        if (a == nullptr) return;
        CHECK(!si.compressed && si.flagOffset == 0 && si.flagPitch == 0 && si.width == w && si.rowBytes == s.pitch);
    }
}

// A pass into the screen surface writes its flag plane's address and pitch to the RB's MRT 0 registers (the flag buffer the surface's
// texture names), in a sysmem pass and in GMEM, and the draw is a UBWC one (TILE6_3, WZYX); what the draw leaves is the surface's
TEST(a_pass_into_the_screen_surface_writes_its_flag_registers) {
    for (int gm = 0; gm < 2; gm++) {
        Rig r;
        const uint32_t w = 128, h = 96;
        const Screen s = screenNumbers(w, h);
        r.fake->addCompressedSurface(7, w, h, kScreenBGRA, s.pitch, 0, s.flagOffset, s.flagPitch, s.size);
        std::string why;
        auto t = screen(r, 7, w, h, kTextureUsageRenderTarget | kTextureUsageRead, &why);
        if (t == nullptr && noMesa(why)) {
            std::printf("       (no Mesa in this build: %s; not run)\n", why.c_str());
            return;
        }
        CHECK(t != nullptr);
        if (t == nullptr) return;
        render::Options o;
        o.gmem = gm != 0;
        RenderPass pass;
        pass.color0 = t.get();
        pass.load = LoadAction::kClear;
        r.fake->recordDrawRegisters(true);
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(flatProgram(), pass, wholeDraw(3, w, h), Bindings{}, Bindings{}, o));
        CHECK(run(*cb));
        CHECK_EQ(r.fake->stats().faults, 0u);
        lastFault(r);
        CHECK(r.fake->stats().ubwcDraws != 0);
        CHECK_EQ(r.fake->stats().lastDraw.mrtTileMode, uint32_t(a6xx::TILE6_3));
        CHECK_EQ(r.fake->stats().lastDraw.mrtSwap, uint32_t(a6xx::WZYX));
        const uint64_t flags = t->flagAddress();
        const uint32_t addr = a6xx::regRbMrtFlagBuffer(a6xx::REG_A6XX_RB_MRT_FLAG_BUFFER_ADDR, 0);
        const uint32_t pitch = a6xx::regRbMrtFlagBuffer(a6xx::REG_A6XX_RB_MRT_FLAG_BUFFER_PITCH, 0);
        size_t written = 0;
        for (const auto& regs : r.fake->drawRegisters()) {
            const auto a = regs.find(addr);
            if (a == regs.end()) continue;
            written++;
            CHECK_EQ(a->second, uint32_t(flags));
            const auto hi = regs.find(addr + 1), p = regs.find(pitch);
            CHECK(hi != regs.end() && p != regs.end());
            if (hi == regs.end() || p == regs.end()) return;
            CHECK_EQ(hi->second, uint32_t(flags >> 32));
            CHECK_EQ(p->second & a6xx::A6XX_RB_MRT_FLAG_BUFFER_PITCH_PITCH__MASK, s.flagPitch >> a6xx::A6XX_RB_MRT_FLAG_BUFFER_PITCH_PITCH__SCALE);
        }
        CHECK(written != 0);
    }
}

// A surface the kernel gives without the compressed fields (a plain one, or any from a kernel before fb_ubwc, which refuses the full
// request and takes the 40 bytes before it) is a linear texture exactly as before: its rows are CPU rows and replace writes them
TEST(a_surface_without_the_compressed_fields_is_a_linear_texture_as_before) {
    {
        Rig r;
        r.fake->addSurface(8, 64, 64, 256, kScreenBGRA);
        std::string why;
        auto t = screen(r, 8, 64, 64, kTextureUsageRenderTarget | kTextureUsageRead, &why);
        CHECK(t != nullptr);
        if (t == nullptr) return;
        CHECK(!t->compressed() && t->contents() != nullptr && t->surface() == 8);
        uint32_t px = 0x11223344u, back = 0;
        CHECK(t->replace(0, 0, 1, 1, &px, 4, &why));
        CHECK(t->read(0, 0, 1, 1, &back, 4, &why));
        CHECK_EQ(back, px);
    }
    {
        Rig r;
        r.fake->oldHakiosSurface = true;   // a kernel before fb_ubwc: the full request is refused, the 40 bytes are answered
        const Screen s = screenNumbers(128, 96);
        r.fake->addCompressedSurface(9, 128, 96, kScreenBGRA, s.pitch, 0, s.flagOffset, s.flagPitch, s.size);
        std::string why;
        auto t = screen(r, 9, 128, 96, kTextureUsageRenderTarget | kTextureUsageRead, &why);
        CHECK(t != nullptr);
        if (t == nullptr) return;
        CHECK(!t->compressed() && t->contents() != nullptr);   // (the kernel does not say it is compressed, so it is linear)
        auto again = screen(r, 9, 128, 96, kTextureUsageRenderTarget | kTextureUsageRead, &why);   // (the same surface again: its info is kept)
        CHECK(again != nullptr && !again->compressed());
    }
}
