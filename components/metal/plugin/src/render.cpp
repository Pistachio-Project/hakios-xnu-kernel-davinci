// The render path (render.hpp): ONE draw of a Program into ONE colour target in SYSMEM mode, as compute.cpp encodes a
// dispatch -- the refusals first, by name, then the table, then the stream group by group under render::Options'
// switches. The register sequence is turnip's sysmem pass and r3d path with fd6 as the second witness (render.hpp's
// file comment names the functions); every value here cites the line it was read at. Nothing of this has run on the
// phone: the fake GPU (fake_gpu.cpp) holds the stream together, hakios-metal-probe stage 9 is what measures it.
//
// SPDX-License-Identifier: MIT
#include "hakios-metal/render.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <tuple>
#include <unordered_map>

#include "hakios-metal/a6xx.hpp"
#include "hakios-metal/command.hpp"
#include "hakios-metal/texture.hpp"

#include <atomic>

namespace hakios::metal {

long boot_arg_number(const char* name, long dflt);   // (gpu.cpp)

namespace render {

namespace {

using namespace a6xx;

bool gmemColsOptOn() {
    static const bool on = boot_arg_number("metal_gmem_cols", 1) != 0;
    return on;
}

// metal_glass_lod / metal_glass_nearmip (the plug-in's boot-args): the samplers of the blur and glass fragment programs read a coarser mip
std::atomic<uint32_t> gGlassLod88{0};      // levels added to the sampler's minimum LOD, 4.8 fixed point (0: off)
std::atomic<bool> gGlassNearMip{false};    // the sampler's mip filter linear -> nearest: one mip's bilinear taps, not two's

// a fragment program of Liquid Glass's blur chain, by its name: the blurs, the glass background, the Vfx downsample (_Isrc) and upsample (_Isup)
bool glassProgram(const char* name) {
    return name != nullptr && (strstr(name, "blur") != nullptr || strstr(name, "glass") != nullptr || strstr(name, "_Isrc") != nullptr ||
                               strstr(name, "_Isup") != nullptr);
}

// the sampler words of a glass program's draw: a mipmapped sampler's minimum LOD raised and/or its mip filter made nearest
void glassSampler(uint32_t w[4], uint32_t cap88) {
    if (w[1] & A6XX_TEX_SAMP_1_MIPFILTER_LINEAR_FAR) return;   // (not a mipmapped sampler)
    // (never past the last level of a texture the draw samples, nor into levels nothing filled: those read zeros, a black backdrop;
    // cap88 is the least of them over the draw's sampled textures, 4.8 fixed point)
    const uint32_t lod = std::min(gGlassLod88.load(std::memory_order_relaxed), cap88);
    if (lod != 0) {
        const uint32_t minLod = ((w[1] & A6XX_TEX_SAMP_1_MIN_LOD__MASK) >> A6XX_TEX_SAMP_1_MIN_LOD__SHIFT) + lod;
        const uint32_t maxLod = (w[1] & A6XX_TEX_SAMP_1_MAX_LOD__MASK) >> A6XX_TEX_SAMP_1_MAX_LOD__SHIFT;
        const uint32_t lo = std::min<uint32_t>(minLod, 4095), hi = std::max(maxLod, lo);
        w[1] = (w[1] & ~(A6XX_TEX_SAMP_1_MIN_LOD__MASK | A6XX_TEX_SAMP_1_MAX_LOD__MASK)) | A6XX_TEX_SAMP_1_MIN_LOD(lo) | A6XX_TEX_SAMP_1_MAX_LOD(hi);
    }
    if (gGlassNearMip.load(std::memory_order_relaxed)) w[0] &= ~A6XX_TEX_SAMP_0_MIPFILTER_LINEAR_NEAR;
}

std::string n(uint64_t v) { return std::to_string(v); }

// what the RB, SP_FS_MRT and the 2D engine's destination are given: the colour column of fd6_format_table.c, which
// differs from the TP's FMT for RGB10A2 (10_10_10_2_UNORM_DEST)
a6xx_format colorFmt(const FormatInfo& f) { return f.rbFmt != FMT6_NONE ? f.rbFmt : f.fmt6; }

bool refuse(std::string* why, const std::string& text) {
    if (why != nullptr) *why = text;
    return false;
}

const char* stageName(const Stage& s) { return s.k.name != nullptr ? s.k.name : s.kind == kStageVertex ? "the vertex stage" : "the fragment stage"; }

void reg(pm4::Stream& st, uint32_t r, uint32_t v) { st.registers(r, &v, 1); }

void reg64(pm4::Stream& st, uint32_t r, uint64_t a) {
    uint32_t v[2] = {uint32_t(a), uint32_t(a >> 32)};
    st.registers(r, v, 2);
}

// consecutive registers from R on, one type-4 (turnip's pkt4 of several)
void regs(pm4::Stream& st, uint32_t r, std::initializer_list<uint32_t> values) {
    uint32_t v[16];
    uint32_t count = 0;
    for (uint32_t x : values) v[count++] = x;
    st.registers(r, v, count);
}

// a type-7 packet of one word
void command1(pm4::Stream& st, uint32_t opcode, uint32_t word) { st.packet(opcode, &word, 1); }

void event(pm4::Stream& st, vgt_event_type e) {
    uint32_t w = eventWrite0(e, false);
    st.packet(CP_EVENT_WRITE, &w, 1);
}

// the 4-word event: VALUE written to ADDRESS when it has completed. turnip's form (tu_emit_raw_event_write,
// tu_cmd_buffer.cc:48-70) has no TIMESTAMP bit; with it the GPU writes a timestamp instead and the wait below never
// ends (28 October, every compute dispatch). The bit is here for the fake GPU's test of that alone.
void eventTimestamp(pm4::Stream& st, vgt_event_type e, uint64_t address, uint32_t value, bool timestampBit) {
    uint32_t w[4] = {eventWrite0(e, timestampBit), uint32_t(address), uint32_t(address >> 32), value};
    st.packet(CP_EVENT_WRITE, w, 4);
}

void waitForWord(pm4::Stream& st, uint64_t address, uint32_t value) {
    uint32_t w[6] = {waitRegMem0(WRITE_EQ, POLL_MEMORY), uint32_t(address), uint32_t(address >> 32), value, ~0u, kDelayLoopCycles};
    st.packet(CP_WAIT_REG_MEM, w, 6);
}

void waitForWordNot(pm4::Stream& st, uint64_t address, uint32_t value) {
    uint32_t w[6] = {waitRegMem0(WRITE_NE, POLL_MEMORY), uint32_t(address), uint32_t(address >> 32), value, ~0u, kDelayLoopCycles};
    st.packet(CP_WAIT_REG_MEM, w, 6);
}

void waitForWordAtLeast(pm4::Stream& st, uint64_t address, uint32_t value) {
    uint32_t w[4] = {0, uint32_t(address), uint32_t(address >> 32), value};
    st.packet(CP_WAIT_MEM_GTE, w, 4);
}

// CP_LOAD_STATE6_GEOM for the vertex stage's loads, _FRAG for the fragment stage's (tu6_stage2opcode, tu_shader.cc:1349;
// fd6_stage2opcode, fd6_emit.h:331-334): the program from GPU memory (ST6_SHADER, 128-byte units) or constants in
// the packet (ST6_CONSTANTS, vec4 units, the two address words zero as Mesa writes them)
uint32_t loadOpcode(const Stage& s) { return s.kind == kStageVertex ? uint32_t(CP_LOAD_STATE6_GEOM) : uint32_t(CP_LOAD_STATE6_FRAG); }
a6xx_state_block shaderBlock(const Stage& s) { return s.kind == kStageVertex ? SB6_VS_SHADER : SB6_FS_SHADER; }

void loadIndirect(pm4::Stream& st, const Stage& s, a6xx_state_type type, uint32_t dstOff, uint32_t units, uint64_t from) {
    uint32_t w[3] = {loadState6_0(dstOff, type, SS6_INDIRECT, shaderBlock(s), units), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(from)),
                     CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t(from >> 32))};
    st.packet(loadOpcode(s), w, 3);
}

void loadDirect(pm4::Stream& st, const Stage& s, a6xx_state_type type, uint32_t dstOff, uint32_t units, const uint32_t* data, uint32_t dwords,
                uint32_t padTo = 0) {
    // (the packet written in place: a vector made for each, to be copied from, was an allocation a load, a dozen a draw)
    const uint32_t header[3] = {loadState6_0(dstOff, type, SS6_DIRECT, shaderBlock(s), units), 0, 0};
    st.packetOf(loadOpcode(s), header, 3, data, dwords, padTo > dwords ? padTo - dwords : 0);
}

// The colour target as RB_MRT[0], SP_FS_MRT_REG[0] and the sRGB registers name it, off the Texture's own fields: the
// format's .rb column is its .tex one for every served format (fd6_format_table.c's VTC rows: RGBA8 :163, BGRA8 :174,
// R32Uint :132, R32Float :136, RGBA16F :249, RGBA32F :284, so FormatInfo::fmt6 and swap are the colour ones too), the
// pitch is the layout's (texturePitch), the layer size the buffer's length (layerBytes2d, 4096-aligned, fdl6_view_init's
// layer_size at fd6_view.c:192), the base the buffer's address (64-aligned by the layout), BASE_GMEM 0 in sysmem
// (r3d_dst, tu_clear_blit.cc:1400). COLOR_UINT/SINT for the pure-integer formats (fd6_view.c:415-418). (texture.hpp
// declares no method for this; texture_test holds the same fields through the same encoders to the 64x64 literals.)
struct MrtWords {
    uint32_t bufInfo, pitch, arrayPitch, baseLo, baseHi, baseGmem, spFsMrtReg;
    bool srgb;
    uint32_t flagLo = 0, flagHi = 0, flagPitch = 0;   // a compressed target's flag buffer (RB_MRT_FLAG_BUFFER), 0 for a linear one
};

// the format RB_MRT_BUF_INFO names (GRAS_LRZ_MRT_BUF_INFO_0 repeats attachment 0's)
a6xx_format mrtFormatOf(uint32_t bufInfo) {
    return a6xx_format((bufInfo & A6XX_RB_MRT_BUF_INFO_COLOR_FORMAT__MASK) >> A6XX_RB_MRT_BUF_INFO_COLOR_FORMAT__SHIFT);
}

// (at mip level LEVEL: its address and its pitch -- fdl6_view_init's base_miplevel, the RB told the level alone)
MrtWords mrtWords(const Texture& t, uint32_t level, uint32_t slice = 0) {
    const FormatInfo& f = t.info();
    const TextureLevel L = t.level(level);
    MrtWords m{};
    // (a layer, a face or a depth plane: the slices are one 2D layout each, sliceBytes apart -- fd6_layout.c's layer_size)
    const uint64_t base = t.levelAddress(level) + (slice != 0 ? uint64_t(slice) * t.sliceBytes() : 0);
    // (a compressed one tiled, its components WZYX whatever the format's swap: "CCU ignores swap and always uses WZYX
    // when tiled", fd6_pipe2swap in fd6_format_table.c:370-375, which is what the sampled view reads it with)
    m.bufInfo = rbMrtBufInfo(colorFmt(f), t.compressed() ? TILE6_3 : TILE6_LINEAR, t.compressed() ? WZYX : f.swap);
    if (t.compressed()) {
        // its flag buffer, as tu6_emit_mrt / fd6 emit_mrt write it (fd6_view.c's FLAG_BUFFER_PITCH: the pitch, the layer
        // size over 4); RB_RENDER_CNTL.FLAG_MRTS turns its use on -- in a tile too, where turnip writes the same words
        // (tu6_emit_mrt and tu6_emit_render_cntl serve both modes)
        m.flagLo = uint32_t(t.flagAddress());
        m.flagHi = uint32_t(t.flagAddress() >> 32);
        m.flagPitch = A6XX_RB_MRT_FLAG_BUFFER_PITCH_PITCH(t.flagPitch()) | A6XX_RB_MRT_FLAG_BUFFER_PITCH_ARRAY_PITCH(t.flagLayerSize() >> 2);
    }
    m.pitch = rbMrtPitch(uint32_t(L.pitch));
    m.arrayPitch = rbMrtArrayPitch(uint32_t(t.backingBytes()));
    m.baseLo = uint32_t(base);
    m.baseHi = uint32_t(base >> 32);
    m.baseGmem = 0;
    m.spFsMrtReg = spFsMrtReg(colorFmt(f), f.element == kElemInt, f.element == kElemUint);
    m.srgb = f.srgb;
    return m;
}

// The 3D IBO table's capacity in descriptors, both stages together (see gfxIbos)
constexpr uint32_t kMaxGfxIbos = (kTableFsAt - kTableVsAt) / 64;

// what both stages share with a compute Kernel, refused as compute.cpp refuses it, plus what the first draw does not
// serve in either stage (render.hpp's list)
bool checkStage(const Stage& s, std::string* why) {
    const Kernel& k = s.k;
    auto name = [&s]() { return std::string(stageName(s)); };   // (built only for a refusal: a string a draw is an allocation a draw)
    if (k.instrlen == 0 || uint64_t(k.numWords) * 4 < uint64_t(k.instrlen) * 128) {
        return refuse(why, name() + ": " + n(k.numWords) + " words do not hold its instrlen of " + n(k.instrlen) + " units");
    }
    if (k.numSamp > 31) {
        return refuse(why, name() + ": numSamp " + n(k.numSamp) + " does not fit SP_xS_CONFIG.NSAMP's 5 bits (31 at most)");
    }
    // A `constant` buffer is a range ir3 pushes or an ldc through a UBO descriptor (uboDescriptors); a `device` one an
    // SSBO through the 3D pipeline's IBO table (gfxIbos), its slots the Metal buffer indices; an image (a write or
    // read_write texture) is a slot of the same table past the SSBOs, at numSsbos + its texture index
    if (k.numIbos < k.numSsbos || k.numSsbos > kMaxVertexBuffers || k.numIbos > kMaxGfxIbos) {
        return refuse(why, name() + " has " + n(k.numIbos) + " IBO slots for " + n(k.numSsbos) + " device buffer(s): the 3D IBO table holds " + n(kMaxGfxIbos) + " for both stages");
    }
    if (k.numUbos > kMaxVertexBuffers) {
        return refuse(why, name() + " indexes " + n(k.numUbos) + " constant buffers: Metal's buffer table has " + n(kMaxVertexBuffers));
    }
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
        // (an image's slot, numSsbos + i, must lie inside the stage's IBO count, or its descriptor would never be loaded)
        if (k.textures[i].kind == kTexImage && k.numSsbos + i >= k.numIbos) {
            return refuse(why, name() + " stores through texture " + n(i) + " as an image, at IBO slot " + n(k.numSsbos + i) + " of its " + n(k.numIbos) + ": the stage's counts disagree");
        }
    }
    if (k.numTextureSlots > kMaxTextureSlots || (k.samplerMask >> kMaxTextureSlots) != 0) {
        return refuse(why, name() + " names texture or sampler indices past " + n(kMaxTextureSlots - 1) + ": the tables hold " + n(kMaxTextureSlots));
    }
    for (uint32_t i = k.numTextureSlots; i < kMaxTextureSlots; i++) {
        if (k.textures[i].kind == kTexSampled) {
            return refuse(why, name() + " samples texture " + n(i) + " past its numTextureSlots of " + n(k.numTextureSlots) + ": the stage's tables disagree");
        }
    }
    if (k.driverParamsOffsetVec4 >= 0 && s.kind != kStageVertex) {
        // an FS's driver params (subgroup size, the fragment density words) are not worked out here
        return refuse(why, name() + " reads driver params at vec4 " + n(uint32_t(k.driverParamsOffsetVec4)) + ": only a vertex stage's are served");
    }
    if (k.driverParamsOffsetVec4 >= 0 && uint32_t(k.driverParamsOffsetVec4) + 1 > k.constlen) {
        return refuse(why, name() + ": its driver params at vec4 " + n(uint32_t(k.driverParamsOffsetVec4)) + " run past its constlen of " + n(k.constlen));
    }
    if (k.constantDataSize != 0 && (k.constantDataUbo == 0 || uint64_t(k.constantDataOffset) + k.constantDataSize > 4ull * k.numWords)) {
        return refuse(why, name() + " carries " + n(k.constantDataSize) + " bytes of constant data that no UBO of ir3's reads, or outside its words");
    }
    uint32_t immUnits = (k.numImmediates + 3) / 4;
    if (immUnits != 0 && k.immediatesOffsetVec4 + immUnits > k.constlen) {
        return refuse(why, name() + ": " + n(immUnits) + " vec4 of constants at " + n(k.immediatesOffsetVec4) + " run past its constlen of " + n(k.constlen));
    }
    return true;
}

// A pushed constant range of a stage as the GPU reads it: DST_OFF, units and the address in the bound buffer -- or, when
// that address is not a multiple of 16, the words themselves. CP_LOAD_STATE6 reads an indirect source from the address
// rounded down to 16 bytes (probe 9o4: bound at 4, 8 or 120 the consts held the 4, 8 or 8 bytes before the colour;
// at 16 the colour), while Metal binds a constant buffer at any multiple of 4 and CoreAnimation binds its uniforms at
// multiples of 8. Such a range is loaded direct from the bytes as they are when the draw is encoded: a snapshot, which
// is what -setFragmentBytes: gives anyway, and what a caller that writes its uniforms before encoding cannot tell apart.
struct PushedRange {
    uint32_t offsetVec4, units;
    uint64_t from;
    std::vector<uint32_t> words;   // non-empty: load these direct instead of reading FROM
    // FROM not a multiple of 16: copied by the command processor to the draw's table at COPY_AT first and loaded from
    // there (placeCopies), or, past the table's room, read by this processor into WORDS. The buffers are write-combined
    // for this processor, and its reads of them go to memory one by one: CoreAnimation binds its uniforms at multiples
    // of 8, and copying them so took 50-160 us a draw on the phone, most of a draw's encoding
    bool copy = false;
    uint32_t copyAt = 0;
    const Buffer* buffer = nullptr;
    uint64_t bufferOffset = 0;
};

// A draw's pushed ranges, kept from draw to draw: the ranges are reset and handed out again with the memory of their WORDS,
// where a vector of fresh ranges made one allocation a range a stage a draw
struct PushedRanges {
    std::vector<PushedRange> pool;
    size_t count = 0;
    void clear() { count = 0; }
    PushedRange& next() {
        if (count == pool.size()) pool.emplace_back();
        PushedRange& p = pool[count++];
        p.words.clear();
        p.copy = false;
        p.copyAt = 0;
        p.buffer = nullptr;
        p.bufferOffset = 0;
        return p;
    }
    std::vector<PushedRange>::iterator begin() { return pool.begin(); }
    std::vector<PushedRange>::iterator end() { return pool.begin() + std::ptrdiff_t(count); }
    std::vector<PushedRange>::const_iterator begin() const { return pool.begin(); }
    std::vector<PushedRange>::const_iterator end() const { return pool.begin() + std::ptrdiff_t(count); }
};

// The stage's pushed ranges against its own [[buffer(n)]] table, by compute's rules (compute.cpp: the range is ir3's,
// in whole vec4 and padded -- a 16-byte float4 is pushed as 64 bytes -- so the read must stay inside the bound object's
// pages, not inside the length bound; it must land inside the stage's constlen). False with *why naming the stage.
bool pushedRanges(const Stage& s, const Bindings& b, PushedRanges* out, std::string* why) {
    const Kernel& k = s.k;
    auto name = [&s]() { return std::string(stageName(s)); };   // (built only for a refusal: a string a draw is an allocation a draw)
    for (uint32_t i = 0; i < k.numUboRanges; i++) {
        const KernelUboRange& r = k.uboRanges[i];
        // the constant data's range (a module's constant table, kernel.hpp: constantDataUbo): its words direct, from
        // the program's own, past their end zeros (ir3 pushes whole vec4, the table need not fill the last)
        if (k.constantDataUbo != 0 && r.block == k.constantDataUbo - 1) {
            if (r.offsetVec4 + r.sizeDwords / 4 > k.constlen) {
                return refuse(why, name() + ": its constant data's range at vec4 " + n(r.offsetVec4) + " runs past its constlen of " + n(k.constlen));
            }
            PushedRange& p = out->next();
            p.offsetVec4 = r.offsetVec4;
            p.units = r.sizeDwords / 4;
            p.from = 0;
            p.words.assign(r.sizeDwords, 0u);
            for (uint32_t d = 0; d < r.sizeDwords; d++) {
                const uint64_t at = uint64_t(r.startDword + d) * 4;
                if (at + 4 <= k.constantDataSize) p.words[d] = k.words[k.constantDataOffset / 4 + r.startDword + d];
            }
            continue;
        }
        if (r.block >= b.buffers.size() || b.buffers[r.block].buffer == nullptr) {
            return refuse(why, name() + ": no buffer bound at index " + n(r.block) + " (its constant buffer)");
        }
        const Binding& x = b.buffers[r.block];
        if (x.offset % 4 != 0 || x.offset > x.buffer->length()) {
            return refuse(why, name() + ": buffer " + n(r.block) + ": offset " + n(x.offset) + " is not a multiple of 4 inside it");
        }
        uint64_t bytes = x.buffer->length() - x.offset, mapped = x.buffer->bo().size() - x.offset;
        if (r.sizeDwords == 0 || r.sizeDwords % 4 != 0) {
            return refuse(why, name() + ": a constant range of " + n(r.sizeDwords) + " dwords, not a whole number of vec4");
        }
        if (r.offsetVec4 + r.sizeDwords / 4 > k.constlen) {
            return refuse(why, name() + ": constant buffer " + n(r.block) + "'s range at vec4 " + n(r.offsetVec4) + " runs past its constlen of " + n(k.constlen));
        }
        // ir3's range is padded to whole vec4 and past them: tri_cflat reads 16 bytes and the range is 64. Where it runs off the
        // object's pages the command processor would read past them, so this processor loads it instead: the bound bytes the
        // range covers -- all a stage may read, by Metal's rules -- and zeros for the padding. iOS 27's window server binds
        // 48 bytes at the last 48 of a page for a draw whose range is 64 (A2Xghfc), every time the lock screen is swiped.
        if (uint64_t(r.startDword) * 4 + uint64_t(r.sizeDwords) * 4 > mapped) {
            if (x.buffer->contents() == nullptr) {
                return refuse(why, name() + " reads " + n(r.sizeDwords * 4) + " bytes at " + n(r.startDword * 4) + " of constant buffer " + n(r.block) + "; " +
                                       n(bytes) + " are bound and " + n(mapped) + " mapped behind the offset, and nothing maps them here to load from");
            }
            PushedRange& p = out->next();
            p.offsetVec4 = r.offsetVec4;
            p.units = r.sizeDwords / 4;
            p.from = 0;
            p.words.assign(r.sizeDwords, 0u);
            const uint8_t* at = static_cast<const uint8_t*>(x.buffer->contents()) + x.offset;
            phase::slowReads++;
            phase::slowReadBytes += bytes < uint64_t(r.sizeDwords) * 4 ? bytes : uint64_t(r.sizeDwords) * 4;
            for (uint32_t d = 0; d < r.sizeDwords; d++) {
                const uint64_t byte = uint64_t(r.startDword + d) * 4;
                if (byte + 4 <= bytes) memcpy(&p.words[d], at + byte, 4);
            }
            continue;
        }
        PushedRange& p = out->next();
        p.offsetVec4 = r.offsetVec4;
        p.units = r.sizeDwords / 4;
        p.from = x.buffer->gpuAddress() + x.offset + 4ull * r.startDword;
        if (p.from % 16 != 0) {
            p.copy = true;
            p.buffer = x.buffer;
            p.bufferOffset = x.offset + 4ull * r.startDword;
        }
    }
    return true;
}

// gl_vert_attrib's VERT_ATTRIB_GENERIC0 (Mesa shader_enums.h): a VS input at this slot + n is [[attribute(n)]]
constexpr uint32_t kVertAttribGeneric0 = 15;

// The served MTLVertexFormats as the fetch reads them: fd6_format_table.c's vertex column (VTC/VT_ rows), the bytes one
// element takes, and whether the decoded value is a float (VFD_DECODE_INSTR.FLOAT: set unless the format is a pure
// integer one, tu_pipeline.cc:2356)
struct VertexFormatInfo {
    VertexFormat format;
    a6xx_format fmt6;
    a3xx_color_swap swap;
    uint32_t bytes;
    bool isFloat;
    const char* name;
};
const VertexFormatInfo kVertexFormats[] = {
    {VertexFormat::kUChar2, FMT6_8_8_UINT, WZYX, 2, false, "UChar2"},   // fd6_format_table.c:97
    {VertexFormat::kUChar3, FMT6_8_8_8_UINT, WZYX, 3, false, "UChar3"},   // fd6_format_table.c:124
    {VertexFormat::kUChar4, FMT6_8_8_8_8_UINT, WZYX, 4, false, "UChar4"},   // fd6_format_table.c:169
    {VertexFormat::kChar2, FMT6_8_8_SINT, WZYX, 2, false, "Char2"},   // fd6_format_table.c:98
    {VertexFormat::kChar3, FMT6_8_8_8_SINT, WZYX, 3, false, "Char3"},   // fd6_format_table.c:125
    {VertexFormat::kChar4, FMT6_8_8_8_8_SINT, WZYX, 4, false, "Char4"},   // fd6_format_table.c:170
    {VertexFormat::kUChar2Normalized, FMT6_8_8_UNORM, WZYX, 2, true, "UChar2Normalized"},   // fd6_format_table.c:95
    {VertexFormat::kUChar3Normalized, FMT6_8_8_8_UNORM, WZYX, 3, true, "UChar3Normalized"},   // fd6_format_table.c:122
    {VertexFormat::kUChar4Normalized, FMT6_8_8_8_8_UNORM, WZYX, 4, true, "UChar4Normalized"},   // fd6_format_table.c:163
    {VertexFormat::kChar2Normalized, FMT6_8_8_SNORM, WZYX, 2, true, "Char2Normalized"},   // fd6_format_table.c:96
    {VertexFormat::kChar3Normalized, FMT6_8_8_8_SNORM, WZYX, 3, true, "Char3Normalized"},   // fd6_format_table.c:123
    {VertexFormat::kChar4Normalized, FMT6_8_8_8_8_SNORM, WZYX, 4, true, "Char4Normalized"},   // fd6_format_table.c:167
    {VertexFormat::kUShort2, FMT6_16_16_UINT, WZYX, 4, false, "UShort2"},   // fd6_format_table.c:151
    {VertexFormat::kUShort3, FMT6_16_16_16_UINT, WZYX, 6, false, "UShort3"},   // fd6_format_table.c:232
    {VertexFormat::kUShort4, FMT6_16_16_16_16_UINT, WZYX, 8, false, "UShort4"},   // fd6_format_table.c:243
    {VertexFormat::kShort2, FMT6_16_16_SINT, WZYX, 4, false, "Short2"},   // fd6_format_table.c:152
    {VertexFormat::kShort3, FMT6_16_16_16_SINT, WZYX, 6, false, "Short3"},   // fd6_format_table.c:233
    {VertexFormat::kShort4, FMT6_16_16_16_16_SINT, WZYX, 8, false, "Short4"},   // fd6_format_table.c:245
    {VertexFormat::kUShort2Normalized, FMT6_16_16_UNORM, WZYX, 4, true, "UShort2Normalized"},   // fd6_format_table.c:149
    {VertexFormat::kUShort3Normalized, FMT6_16_16_16_UNORM, WZYX, 6, true, "UShort3Normalized"},   // fd6_format_table.c:230
    {VertexFormat::kUShort4Normalized, FMT6_16_16_16_16_UNORM, WZYX, 8, true, "UShort4Normalized"},   // fd6_format_table.c:239
    {VertexFormat::kShort2Normalized, FMT6_16_16_SNORM, WZYX, 4, true, "Short2Normalized"},   // fd6_format_table.c:150
    {VertexFormat::kShort3Normalized, FMT6_16_16_16_SNORM, WZYX, 6, true, "Short3Normalized"},   // fd6_format_table.c:231
    {VertexFormat::kShort4Normalized, FMT6_16_16_16_16_SNORM, WZYX, 8, true, "Short4Normalized"},   // fd6_format_table.c:241
    {VertexFormat::kHalf2, FMT6_16_16_FLOAT, WZYX, 4, true, "Half2"},   // fd6_format_table.c:155
    {VertexFormat::kHalf3, FMT6_16_16_16_FLOAT, WZYX, 6, true, "Half3"},   // fd6_format_table.c:236
    {VertexFormat::kHalf4, FMT6_16_16_16_16_FLOAT, WZYX, 8, true, "Half4"},   // fd6_format_table.c:249
    {VertexFormat::kFloat, FMT6_32_FLOAT, WZYX, 4, true, "Float"},   // fd6_format_table.c:136
    {VertexFormat::kFloat2, FMT6_32_32_FLOAT, WZYX, 8, true, "Float2"},   // fd6_format_table.c:258
    {VertexFormat::kFloat3, FMT6_32_32_32_FLOAT, WZYX, 12, true, "Float3"},   // fd6_format_table.c:272
    {VertexFormat::kFloat4, FMT6_32_32_32_32_FLOAT, WZYX, 16, true, "Float4"},   // fd6_format_table.c:284
    {VertexFormat::kInt, FMT6_32_SINT, WZYX, 4, false, "Int"},   // fd6_format_table.c:133
    {VertexFormat::kInt2, FMT6_32_32_SINT, WZYX, 8, false, "Int2"},   // fd6_format_table.c:255
    {VertexFormat::kInt3, FMT6_32_32_32_SINT, WZYX, 12, false, "Int3"},   // fd6_format_table.c:269
    {VertexFormat::kInt4, FMT6_32_32_32_32_SINT, WZYX, 16, false, "Int4"},   // fd6_format_table.c:280
    {VertexFormat::kUInt, FMT6_32_UINT, WZYX, 4, false, "UInt"},   // fd6_format_table.c:132
    {VertexFormat::kUInt2, FMT6_32_32_UINT, WZYX, 8, false, "UInt2"},   // fd6_format_table.c:254
    {VertexFormat::kUInt3, FMT6_32_32_32_UINT, WZYX, 12, false, "UInt3"},   // fd6_format_table.c:268
    {VertexFormat::kUInt4, FMT6_32_32_32_32_UINT, WZYX, 16, false, "UInt4"},   // fd6_format_table.c:278
    {VertexFormat::kUChar4Normalized_BGRA, FMT6_8_8_8_8_UNORM, WXYZ, 4, true, "UChar4Normalized_BGRA"},   // fd6_format_table.c:174
    {VertexFormat::kUChar, FMT6_8_UINT, WZYX, 1, false, "UChar"},   // fd6_format_table.c:46
    {VertexFormat::kChar, FMT6_8_SINT, WZYX, 1, false, "Char"},   // fd6_format_table.c:47
    {VertexFormat::kUCharNormalized, FMT6_8_UNORM, WZYX, 1, true, "UCharNormalized"},   // fd6_format_table.c:44
    {VertexFormat::kCharNormalized, FMT6_8_SNORM, WZYX, 1, true, "CharNormalized"},   // fd6_format_table.c:45
    {VertexFormat::kUShort, FMT6_16_UINT, WZYX, 2, false, "UShort"},   // fd6_format_table.c:72
    {VertexFormat::kShort, FMT6_16_SINT, WZYX, 2, false, "Short"},   // fd6_format_table.c:73
    {VertexFormat::kUShortNormalized, FMT6_16_UNORM, WZYX, 2, true, "UShortNormalized"},   // fd6_format_table.c:70
    {VertexFormat::kShortNormalized, FMT6_16_SNORM, WZYX, 2, true, "ShortNormalized"},   // fd6_format_table.c:71
    {VertexFormat::kHalf, FMT6_16_FLOAT, WZYX, 2, true, "Half"},   // fd6_format_table.c:76
};
const VertexFormatInfo* vertexFormatInfo(VertexFormat f) {
    for (const VertexFormatInfo& i : kVertexFormats) {
        if (i.format == f) return &i;
    }
    return nullptr;
}

// What the vertex fetch registers get: decode entry n per [[attribute(n)]] up to the highest one the VS reads (holes
// zero, as turnip writes them), fetch entry b per Metal buffer index used.
struct VertexFetch {
    uint32_t count = 0;            // VFD_CONTROL_0.FETCH_CNT = DECODE_CNT (turnip writes both as the attribute count)
    uint32_t decode[kMaxVertexAttributes] = {};
    uint32_t stepRate[kMaxVertexAttributes] = {};
    uint32_t dest[kMaxVertexAttributes] = {};
    uint32_t usedMask = 0;         // bit b: Metal buffer index b is fetched from (base, size and stride are read only there)
    uint64_t base[kMaxVertexBuffers];
    uint32_t size[kMaxVertexBuffers];
    uint32_t stride[kMaxVertexBuffers];
    uint32_t touched = 0;          // the entries of decode, stepRate and dest written since the last reset (a refusal leaves some)
    // for the next draw: only what the last one wrote is cleared, not the whole 0.9 KB (hakios-xnu-kernel's upstream, 583f1df3,
    // does the same: usedMask and a memset of the count entries). Entries past `touched` are zero from the first draw's
    // reset, and the buffers' base, size and stride are never read where usedMask is clear.
    void reset() {
        static_assert(kMaxVertexBuffers <= 32, "usedMask is 32 bits");
        memset(decode, 0, touched * sizeof(decode[0]));
        memset(stepRate, 0, touched * sizeof(stepRate[0]));
        memset(dest, 0, touched * sizeof(dest[0]));
        count = 0;
        usedMask = 0;
        touched = 0;
    }
};

// The VS's attributes against the descriptor and the VS's own [[buffer(n)]] table. Refused by name: an attribute the
// descriptor does not describe, a format not served, an offset or stride past the 12-bit fields (a6xx.xml:4620-4634),
// a step other than per vertex, a stride of 0, no buffer bound at the layout's index, and a fetch that reads past the
// bound length for the draw's last vertex (Metal requires the bytes to be there; the GPU would read whatever follows).
bool vertexFetch(const Stage& vs, const VertexDescriptor& vd, const Draw& draw, const Bindings& b, VertexFetch* f, std::string* why) {
    auto name = [&vs]() { return std::string(stageName(vs)); };   // (built only for a refusal: a string a draw is an allocation a draw)
    for (uint32_t i = 0; i < vs.numInputs; i++) {
        const StageInput& in = vs.inputs[i];
        if (in.sysval || in.regid == kRegidNone) continue;
        if (in.slot < kVertAttribGeneric0 || in.slot - kVertAttribGeneric0 >= kMaxVertexAttributes) {
            return refuse(why, name() + ": an input at slot " + n(in.slot) + " that is not a [[stage_in]] attribute");
        }
        const uint32_t loc = in.slot - kVertAttribGeneric0;
        const VertexAttribute& a = vd.attributes[loc];
        if (a.format == VertexFormat::kInvalid) {
            return refuse(why, name() + " reads [[attribute(" + n(loc) + ")]], which the vertex descriptor does not describe");
        }
        const VertexFormatInfo* fi = vertexFormatInfo(a.format);
        if (fi == nullptr) {
            return refuse(why, name() + ": [[attribute(" + n(loc) + ")]] is MTLVertexFormat " + n(uint32_t(a.format)) +
                                   ": the 1010102, RG11B10 and RGB9E5 formats are not served");
        }
        if (a.bufferIndex >= kMaxVertexBuffers) {
            return refuse(why, name() + ": [[attribute(" + n(loc) + ")]] is fetched from buffer " + n(a.bufferIndex) + ": the layouts are 0 to 30");
        }
        if (a.offset > 0xfff) {
            return refuse(why, name() + ": [[attribute(" + n(loc) + ")]] at offset " + n(a.offset) + ": VFD_DECODE_INSTR.OFFSET holds 12 bits");
        }
        const VertexLayout& l = vd.layouts[a.bufferIndex];
        const bool perInstance = l.step == VertexStep::kPerInstance;
        if (l.step != VertexStep::kPerVertex && !perInstance) {
            return refuse(why, name() + ": buffer " + n(a.bufferIndex) + " steps " + (l.step == VertexStep::kConstant ? "constantly" : "in an unknown way") +
                                   ": per-vertex and per-instance fetch are served");
        }
        if (perInstance && l.stepRate == 0) {
            return refuse(why, name() + ": buffer " + n(a.bufferIndex) + " steps per instance at a rate of 0: Metal's step rate is 1 or more");
        }
        if (l.stride == 0 || l.stride > 0xfff) {
            return refuse(why, name() + ": buffer " + n(a.bufferIndex) + "'s stride of " + n(l.stride) + ": 1 to 4095 bytes (VFD_FETCH_STRIDE holds 12 bits)");
        }
        if (a.bufferIndex >= b.buffers.size() || b.buffers[a.bufferIndex].buffer == nullptr) {
            return refuse(why, name() + ": no buffer bound at index " + n(a.bufferIndex) + " (the vertex buffer of [[attribute(" + n(loc) + ")]])");
        }
        const Binding& x = b.buffers[a.bufferIndex];
        if (x.offset > x.buffer->length()) {
            return refuse(why, name() + ": buffer " + n(a.bufferIndex) + ": offset " + n(x.offset) + " lies past its end");
        }
        const uint64_t bytes = x.buffer->length() - x.offset;
        // the last element the draw fetches: for a per-instance attribute baseInstance + (instanceCount - 1) / stepRate
        // (VFD_INSTANCE_START_OFFSET is added after the divisor, as Vulkan's firstInstance is); for a per-vertex
        // one the last vertex, which an indexed draw names only in its index buffer -- there the check is the GPU's own
        // (VFD_FETCH_SIZE bounds the fetch: an index past it reads zeros, robust-buffer style, not what follows)
        // (an indirect draw's counts are the GPU's to read: every attribute is bounded by the fetch size alone, as above)
        if ((!perInstance && draw.indexBuffer != nullptr) || draw.indirect != nullptr) {
            f->decode[loc] = vfdDecodeInstr(a.bufferIndex, a.offset, perInstance, fi->fmt6, fi->swap, fi->isFloat);
            f->stepRate[loc] = perInstance ? l.stepRate : 0;
            f->touched = std::max(f->touched, loc + 1);
        } else {
            const uint64_t last = perInstance ? uint64_t(draw.baseInstance) + uint64_t(draw.instanceCount == 0 ? 0 : draw.instanceCount - 1) / l.stepRate
                                              : uint64_t(draw.vertexStart) + (draw.vertexCount == 0 ? 0 : draw.vertexCount - 1);
            const uint64_t need = last * l.stride + a.offset + fi->bytes;
            if (need > bytes) {
                return refuse(why, name() + ": [[attribute(" + n(loc) + ")]] of " + (perInstance ? "instance step " : "vertex ") + n(uint32_t(last)) + " ends at byte " +
                                       n(need) + " of buffer " + n(a.bufferIndex) + "; " + n(bytes) + " are bound");
            }
            // per instance: INSTANCED and the divisor in VFD_DECODE_STEP_RATE (tu6_emit_vertex_input, tu_pipeline.cc:2345-2354);
            // per vertex: turnip's divisor 0, unread when not INSTANCED (fd6 writes 1, fd6_context.cc:97-98)
            f->decode[loc] = vfdDecodeInstr(a.bufferIndex, a.offset, perInstance, fi->fmt6, fi->swap, fi->isFloat);
            f->stepRate[loc] = perInstance ? l.stepRate : 0;
            f->touched = std::max(f->touched, loc + 1);
        }
        f->dest[loc] = vfdDestCntlInstr(in.compmask, in.regid);
        f->count = std::max(f->count, loc + 1);
        f->usedMask |= 1u << a.bufferIndex;
        f->base[a.bufferIndex] = x.buffer->gpuAddress() + x.offset;
        f->size[a.bufferIndex] = uint32_t(std::min<uint64_t>(bytes, 0xffffffffu));
        f->stride[a.bufferIndex] = l.stride;
    }
    // the unused decode entries below the count: VFD_DEST_CNTL_INSTR writes no register (turnip :1606-1610)
    for (uint32_t loc = 0; loc < f->count; loc++) {
        if (f->decode[loc] == 0) f->dest[loc] = vfdDestCntlInstr(0, kRegidNone);
    }
    return true;
}

bool finite(double v) { return std::isfinite(v); }

// float to IEEE half, rounding to nearest even as _mesa_float_to_half does (r2d_clear_value's R2D_FLOAT16 branch)
uint32_t halfOf(float f) {
    uint32_t x;
    memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const uint32_t absx = x & 0x7fffffffu;
    if (absx > 0x7f800000u) return sign | 0x7e00u;            // NaN: a quiet one
    if (absx >= 0x477ff000u) return sign | 0x7c00u;           // rounds to or past 65520: infinity
    if (absx < 0x38800000u) {                                 // below the smallest normal half: a subnormal or 0
        float a;
        memcpy(&a, &absx, 4);
        return sign | uint32_t(std::nearbyint(double(a) * 16777216.0));   // in units of 2^-24, round-half-even
    }
    const uint32_t mant = absx & 0x007fffffu;
    uint32_t h = ((absx >> 23) - 112u) << 10 | (mant >> 13);
    const uint32_t rest = mant & 0x1fffu;
    if (rest > 0x1000u || (rest == 0x1000u && (h & 1u))) h++;
    return sign | h;
}

// util_format_linear_to_srgb_float (u_format_srgb.h), in float as Mesa computes it
float linearToSrgb(float c) {
    if (!(c > 0.0f)) return 0.0f;
    if (c < 0.0031308f) return 12.92f * c;
    if (c < 1.0f) return 1.055f * std::pow(c, 0.41666f) - 0.055f;
    return 1.0f;
}

// tu_pack_float32_for_unorm(v, 8): _mesa_lroundevenf(CLAMP(v, 0, 1) * 255)
uint32_t unorm8Of(float v) {
    float c = v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f;
    return uint32_t(std::nearbyint(c * 255.0f));
}

// What a Clear writes: the 2D engine's intermediate format and RB_2D_SRC_SOLID_C0..3, the clear colour packed per
// channel as r2d_clear_value packs it (tu_clear_blit.cc:166-231). The channels a format does not have stay 0 (the
// swizzle > W skip), RGBA order whatever the memory order: RB_2D_DST_INFO's swap places them. Metal hands the colour
// as doubles; an integer target takes it as integers, which must be whole and in range to mean anything.
struct ClearWords {
    uint32_t ifmt;
    uint32_t value[4];
};

uint32_t channelsOf(const FormatInfo& f) {
    switch (f.fmt6) {
    case FMT6_8_UNORM: case FMT6_16_FLOAT: case FMT6_32_UINT: case FMT6_32_FLOAT: case FMT6_16_UNORM: case FMT6_16_UINT: case FMT6_16_SINT: return 1;
    case FMT6_8_8_UNORM: case FMT6_16_16_FLOAT: case FMT6_32_32_FLOAT: return 2;
    case FMT6_5_6_5_UNORM: case FMT6_11_11_10_FLOAT: return 3;
    default: return 4;
    }
}

bool clearWords(const FormatInfo& f, const double colour[4], ClearWords* out, std::string* why) {
    for (int i = 0; i < 4; i++) {
        if (!std::isfinite(colour[i])) {
            return refuse(why, std::string("a clear colour with a non-finite channel (") + "channel " + n(uint32_t(i)) + ") into " + f.name);
        }
    }
    *out = ClearWords{};
    const uint32_t channels = channelsOf(f);
    switch (f.fmt6) {
    case FMT6_A8_UNORM:
        // the one channel is alpha (A8's swizzle is 0, 0, 0, X: r2d_clear_value fills only the channels a swizzle names)
        out->ifmt = R2D_UNORM8;
        out->value[3] = unorm8Of(float(colour[3]));
        return true;
    // (5- and 6-bit channels go through the 2D engine's 8-bit unorm too: turnip's format_to_ifmt picks by the red
    // channel's size, 4, 5 and 8 alike, tu_clear_blit.cc:55-59)
    case FMT6_8_UNORM: case FMT6_8_8_UNORM: case FMT6_8_8_8_8_UNORM: case FMT6_5_6_5_UNORM: case FMT6_5_5_5_1_UNORM:
        out->ifmt = f.srgb ? R2D_UNORM8_SRGB : R2D_UNORM8;
        for (uint32_t i = 0; i < channels; i++) {
            const float linear = float(colour[i]);
            out->value[i] = unorm8Of(f.srgb && i < 3 ? linearToSrgb(linear) : linear);
        }
        return true;
    // (11- and 10-bit float channels through 16-bit float too: turnip's format_to_ifmt picks by the red channel's size)
    case FMT6_16_FLOAT: case FMT6_16_16_FLOAT: case FMT6_16_16_16_16_FLOAT: case FMT6_11_11_10_FLOAT: case FMT6_10_10_10_2_UNORM:
        out->ifmt = R2D_FLOAT16;
        for (uint32_t i = 0; i < channels; i++) {
            // BGR10_XR stored as RGB10A2Unorm (xr10=1) holds 0..1: an extended-range clear colour is cut to it here rather than
            // left to the 2D engine's convert, so what the words carry is what lands. Only that alias: a real RGB10A2Unorm
            // target (and BGR10_XR with xr10 off, RGBA16Float) keeps its words as they were. NaN clamps to 0.
            float c = float(colour[i]);
            if (f.format == PixelFormat::kBGR10_XR && f.fmt6 == FMT6_10_10_10_2_UNORM) c = !(c > 0.0f) ? 0.0f : (c > 1.0f ? 1.0f : c);
            out->value[i] = halfOf(c);
        }
        return true;
    case FMT6_32_FLOAT: case FMT6_32_32_FLOAT: case FMT6_32_32_32_32_FLOAT:
        out->ifmt = R2D_FLOAT32;
        for (uint32_t i = 0; i < channels; i++) out->value[i] = fui(float(colour[i]));
        return true;
    case FMT6_32_UINT: case FMT6_32_32_32_32_UINT:
        out->ifmt = R2D_INT32;
        for (uint32_t i = 0; i < channels; i++) {
            const double c = colour[i];
            if (c < 0.0 || c > 4294967295.0 || c != std::floor(c)) {
                return refuse(why, "a clear colour of " + std::to_string(c) + " in channel " + n(i) + " of " + f.name + ": an integer target takes whole numbers 0 to 4294967295");
            }
            out->value[i] = uint32_t(c);
        }
        return true;
    default:
        return refuse(why, std::string("a Clear of ") + f.name + ": the 2D engine's intermediate format for it is not worked out here");
    }
}

// The FS's texture and sampler tables, Gallium's FS_TEX group (fd6_texture.cc:575-687 with SB6_FS_TEX, SP_FS_TEX_*):
// the descriptors of the sampled textures at their Metal indices (64 bytes each; a slot the FS does not sample a zero
// descriptor, Gallium's dummy_view), and at least one sampler descriptor whenever a texture is loaded (16 bytes each, a
// slot without a sampler zeros, dummy_sampler) -- compute's rule (compute.cpp), the table in the pass's kTableFsAt.
// Every prefetch's slots must name a loaded texture and a bound sampler: the prefetch reads them before the FS's
// first instruction, and a slot past the count would be a stale descriptor.
constexpr uint32_t kFsTexConstAt = kTableFsAt;                       // kMaxTextureSlots * 64 = 1024 bytes, 64-aligned
constexpr uint32_t kFsTexSampAt = kTableFsAt + kMaxTextureSlots * 64;  // kMaxTextureSlots * 16 = 256 bytes
// The VS's, the same group into SB6_VS_TEX by CP_LOAD_STATE6_GEOM with SP_VS_TEX_* (fd6_texture.cc's VS_TEX): past the
// FS's, as the VS's own part of the table is the 3D IBO table's (kGfxIboAt) and full with it.
constexpr uint32_t kVsTexConstAt = kFsTexSampAt + kMaxTextureSlots * 16;
constexpr uint32_t kVsTexSampAt = kVsTexConstAt + kMaxTextureSlots * 64;
static_assert(kVsTexConstAt % 64 == 0 && kVsTexSampAt + kMaxTextureSlots * 16 <= kTableFsAt + 4096, "the two stages' tables fit the FS's part of the pass's table");
// ...and past them the copies of the constant ranges bound where the command processor cannot load from (PushedRange::copy)
constexpr uint32_t kConstCopyAt = kVsTexSampAt + kMaxTextureSlots * 16;
constexpr uint32_t kConstCopyEnd = kTableFsAt + 4096;
static_assert(kConstCopyAt % 16 == 0 && kConstCopyAt < kConstCopyEnd, "room for the constant copies, 16-aligned");

// Each range to be copied a place in the table's copy room, in order; one that does not fit is read here instead (its
// buffer's pages are this processor's to read, slowly). False with *why when that buffer is mapped nowhere.
bool placeCopies(PushedRanges* ranges, uint32_t* at, const Stage& stage, std::string* why) {
    for (PushedRange& r : *ranges) {
        if (!r.copy) continue;
        if (*at + r.units * 16 <= kConstCopyEnd) {
            r.copyAt = *at;
            *at += r.units * 16;
            continue;
        }
        if (r.buffer->contents() == nullptr) {
            return refuse(why, std::string(stageName(stage)) + ": a constant buffer is bound at an address the CP cannot load from (not a multiple of 16), the table has no room to copy it to, and it is mapped nowhere to copy from");
        }
        r.copy = false;
        phase::slowReads++;
        phase::slowReadBytes += 16ull * r.units;
        r.words.resize(r.units * 4);
        memcpy(r.words.data(), static_cast<const uint8_t*>(r.buffer->contents()) + r.bufferOffset, 16ull * r.units);
    }
    return true;
}

struct StageTextures {
    uint32_t numTex = 0, numSamp = 0;
    // (the first numTex rows of texWords and numSamp of sampWords are set, by stageTextures, and the rest never read:
    // a draw with no texture, most of them, does not pay for 1.3 KB of zeros a stage)
    uint32_t texWords[kMaxTextureSlots][16];
    uint32_t sampWords[kMaxTextureSlots][4];
};

const char* elementOf(uint8_t e) { return e == kElemFloat ? "float" : e == kElemUint ? "uint" : e == kElemInt ? "int" : "?"; }

// colour attachment I of a pass in one shape (attachment 0 is the pass's own fields, 1 to 7 its `more`)
struct Attachment {
    const Texture* texture;
    uint32_t level;
    LoadAction load;
    StoreAction store;
    const double* clearColor;
    uint32_t slice = 0;   // the layer, face or depth plane: its memory is that many slices on (Texture::sliceBytes)
};
Attachment attachmentOf(const RenderPass& p, uint32_t i);

// The pass's window: the smallest of its colour attachments at their levels, as Metal's render target size is when they
// differ -- QuartzCore's variable blur draws into a 576 x 80 target beside a 1152 x 160 one it does not write. Each
// attachment keeps its own pitch and base; the window scissor keeps every write inside the smallest.
std::pair<uint32_t, uint32_t> windowOf(const RenderPass& pass) {
    uint32_t w = ~0u, h = ~0u;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture == nullptr || a.level >= a.texture->levels()) continue;
        const TextureLevel L = a.texture->level(a.level);
        w = std::min(w, L.width);
        h = std::min(h, L.height);
    }
    // a pass of depth alone (a shadow map's) is the depth attachment's size; beside colour it is the same size (checkTarget)
    if (pass.depth != nullptr) {
        w = std::min(w, pass.depth->level(pass.depthLevel).width);
        h = std::min(h, pass.depth->level(pass.depthLevel).height);
    }
    return {w, h};
}

// the first attachment the pass has, colour before depth: what a draw's defaults (viewport, the LRZ's format) take
const Texture* firstAttachment(const RenderPass& pass) {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (attachmentOf(pass, i).texture != nullptr) return attachmentOf(pass, i).texture;
    }
    return pass.depth;
}

Attachment attachmentOf(const RenderPass& p, uint32_t i) {
    if (i == 0) return Attachment{p.color0, p.level, p.load, p.store, p.clearColor, p.slice};
    const ColorAttachment& c = p.more[i - 1];
    return Attachment{c.texture, c.level, c.load, c.store, c.clearColor, c.slice};
}

bool stageTextures(const Stage& fs, const Bindings& b, const RenderPass& pass, StageTextures* out, std::string* why, const GmemPlan* gmem = nullptr) {
    const Kernel& k = fs.k;
    auto name = [&fs]() { return std::string(stageName(fs)); };   // (built only for a refusal)
    out->numTex = k.numTextureSlots;
    if (out->numTex == 0) {
        if (fs.numSamplerPrefetch != 0) {
            return refuse(why, name() + " prefetches a texture and loads none: ir3's tables disagree");
        }
        return true;
    }
    memset(out->texWords, 0, size_t(out->numTex) * sizeof out->texWords[0]);
    for (uint32_t t = 0; t < out->numTex; t++) {
        const KernelTexture& kt = k.textures[t];
        if (kt.kind != kTexSampled) continue;
        if (kt.fbTarget != 0) {
            // a framebuffer fetch's slot (compiler.cpp: lowerFbRead): the attachment it reads, at the level the pass draws
            const Attachment a = attachmentOf(pass, kt.fbTarget - 1u);
            if (a.texture == nullptr) {
                return refuse(why, name() + " reads [[color(" + n(kt.fbTarget - 1u) + ")]] through framebuffer fetch and the pass has no colour attachment " +
                                       n(kt.fbTarget - 1u));
            }
            if (a.slice != 0) {
                return refuse(why, name() + " reads [[color(" + n(kt.fbTarget - 1u) + ")]] through framebuffer fetch from slice " + n(a.slice) +
                                       ": a fetch from a layer, face or plane past the first is not served");
            }
            TexConst d = a.texture->levelDescriptor(a.level);
            if (gmem != nullptr) {
                // In a tile the attachment is its bin in GMEM, which the fetch reads where the draws before it in the
                // tile left it (tu_emit_input_attachments' patch for GMEM): GMEM's layout, the bin's width a row, the bin
                // at GMEM's base (kGmemBase: 0 on the A635, the A650 family; 1 MiB on the A618, as Linux answers) plus the
                // attachment's place; the TP takes the tile's corner off the coordinates (SP_TP_WINDOW_OFFSET). No
                // swap: GMEM holds the components in the RB's order, and the store puts the swap back.
                d.dword[0] &= ~(A6XX_TEX_CONST_0_TILE_MODE__MASK | A6XX_TEX_CONST_0_SWAP__MASK);
                d.dword[0] |= A6XX_TEX_CONST_0_TILE_MODE(TILE6_2);
                d.dword[2] = A6XX_TEX_CONST_2_TYPE(A6XX_TEX_2D) | A6XX_TEX_CONST_2_PITCH(gmem->binW * a.texture->info().bytesPerPixel);
                d.dword[3] = 0;
                d.dword[4] = kGmemBase + gmem->base[kt.fbTarget - 1u];   // (GMEM's own base: 1 MiB on the A618)
                d.dword[5] &= A6XX_TEX_CONST_5_DEPTH__MASK;
                for (uint32_t w = 6; w < 16; w++) d.dword[w] = 0;
            }
            memcpy(out->texWords[t], d.dword, sizeof d.dword);
            continue;
        }
        if (t >= b.textures.size() || b.textures[t] == nullptr) {
            return refuse(why, name() + ": no texture bound at index " + n(t));
        }
        const Texture* tex = b.textures[t];
        if (kt.isNull || ((b.nullMask >> t) & 1) != 0) {
            // The null texture's slot, bound by the draw (CommandQueue::nullTexture), and sampled in whatever dimension
            // and class the shader asked for it in -- fixed_frag_lph_cph asks as 2D and as 3D through the one slot, and
            // the table has no 17th for a second descriptor. One 2D 1x1 descriptor serves both: on the phone a 3D sample
            // through it reads its one texel as the 2D sample does (probe 9s), so whatever is in that texel is what both read.
            TexConst d = tex->sampledDescriptor();
            memcpy(out->texWords[t], d.dword, sizeof d.dword);
            continue;
        }
        if (!tex->isShaped(kt)) {
            return refuse(why, name() + " samples texture " + n(t) + " as " +
                                   (kt.dim == kTexDim1D ? "1D" : kt.dim == kTexDim2D ? "2D" : kt.dim == kTexDim3D ? "3D" : kt.dim == kTexDimCube ? "a cube" : kt.dim == kTexDimMS ? "2D multisample" : "another kind") +
                                   (kt.isArray ? " array" : "") + " and texture " + n(t) + " is of type " + n(uint32_t(tex->type())) +
                                   ": 1D, 2D, 2D array, 2D multisample, cube and 3D, each as itself, are served in a draw");
        }
        if (kt.element != tex->info().element) {
            return refuse(why, "texture " + n(t) + " is " + tex->info().name + " (" + elementOf(tex->info().element) + "); " + name() + " reads it as texture2d<" +
                                   elementOf(kt.element) + ">");
        }
        if ((tex->usage() & kTextureUsageRead) == 0) {
            return refuse(why, "texture " + n(t) + " was made without shader-read usage; " + name() + " samples it");
        }
        TexConst d = tex->sampledDescriptor();
        memcpy(out->texWords[t], d.dword, sizeof d.dword);
    }
    out->numSamp = 1;
    for (uint32_t m = 0; m < kMaxTextureSlots; m++) {
        if ((k.samplerMask >> m) & 1) out->numSamp = m + 1;
    }
    memset(out->sampWords, 0, size_t(out->numSamp) * sizeof out->sampWords[0]);
    uint32_t glassCap88 = 0xffffffffu;
    for (uint32_t t = 0; t < out->numTex; t++) {
        const KernelTexture& kt = k.textures[t];
        if (kt.kind != kTexSampled || kt.isNull || t >= b.textures.size() || b.textures[t] == nullptr || ((b.nullMask >> t) & 1) != 0) continue;
        const Texture* tx = b.textures[t];
        glassCap88 = std::min(glassCap88, tx->levels() > 1 && tx->mipsGenerated() ? (tx->levels() - 1) * 256u : 0u);
    }
    const bool glassOn = (gGlassLod88.load(std::memory_order_relaxed) != 0 || gGlassNearMip.load(std::memory_order_relaxed)) && glassProgram(k.name);
    for (uint32_t m = 0; m < out->numSamp; m++) {
        if (((k.samplerMask >> m) & 1) == 0) continue;
        if (m >= b.samplers.size() || b.samplers[m] == nullptr) {
            // nothing bound: Metal leaves a sample through it undefined, and an uber shader declares samplers a draw does
            // not reach. All-zero words are a valid sampler (nearest, repeat), so what such a slot reads is defined here.
            memset(out->sampWords[m], 0, 16);
            continue;
        }
        memcpy(out->sampWords[m], b.samplers[m]->words, 16);
        if (glassOn && b.samplers[m]->words[0] != 0) glassSampler(out->sampWords[m], glassCap88);
    }
    if (fs.numSamplerPrefetch > kMaxSamplerPrefetch) {
        return refuse(why, name() + " has " + n(fs.numSamplerPrefetch) + " texture prefetches: ir3 makes at most " + n(kMaxSamplerPrefetch));
    }
    for (uint32_t i = 0; i < fs.numSamplerPrefetch; i++) {
        const SamplerPrefetch& pf = fs.prefetch[i];
        if (pf.bindless != 0) {
            return refuse(why, name() + "'s prefetch " + n(i) + " is bindless: the textures here are SB6_FS_TEX tables");
        }
        if (pf.cmd != TEX_PREFETCH_SAM) {
            return refuse(why, name() + "'s prefetch " + n(i) + " is not a plain sample (TEX_PREFETCH_SAM): no other prefetch is written here");
        }
        if (pf.texId >= out->numTex || k.textures[pf.texId].kind != kTexSampled || ((k.samplerMask >> pf.sampId) & 1) == 0) {
            return refuse(why, name() + "'s prefetch " + n(i) + " samples texture " + n(pf.texId) + " with sampler " + n(pf.sampId) +
                                   ": not a texture and a sampler the FS declares");
        }
    }
    return true;
}

// The UBO descriptors a stage's ldc reads through: one per UBO ir3 counts (num_ubos, the highest constant buffer index
// it addresses plus one; the AIR front end numbers UBOs by Metal's [[buffer(n)]]), the bound buffer past its offset and
// its length in vec4, as fd6_emit_ubos writes them (fd6_const.cc:284-295). ir3 counts num_ubos as one past the highest
// block an ldc still reads (track_ubo_use, ir3_nir_analyze_ubo_ranges.c:252-263), so that one must be bound; an index
// below it may be one no ldc reads (QuartzCore's path_blit_vert_lph reads 1 and 2 and leaves 0 unbound), and an
// unbound one there gets a descriptor of size 0, which the ldc's bound check turns into zeros, rather than whatever
// the block held.
bool uboDescriptors(const Stage& s, const Bindings& b, uint64_t program, std::vector<uint32_t>* out, std::string* why) {
    auto name = [&s]() { return std::string(stageName(s)); };   // (built only for a refusal: a string a draw is an allocation a draw)
    out->clear();
    for (uint32_t u = 0; u < s.k.numUbos; u++) {
        if (s.k.constantDataUbo != 0 && u == s.k.constantDataUbo - 1) {
            // the constant data, where the program's words were uploaded (they carry it at constantDataOffset)
            uint32_t d[2];
            uboDescriptor(program + s.k.constantDataOffset, (s.k.constantDataSize + 15) / 16, d);
            out->push_back(d[0]);
            out->push_back(d[1]);
            continue;
        }
        if (u >= b.buffers.size() || b.buffers[u].buffer == nullptr) {
            if (u + 1 == s.k.numUbos) {
                return refuse(why, name() + ": no buffer bound at index " + n(u) + " (a constant buffer it indexes)");
            }
            out->push_back(0);
            out->push_back(0);
            continue;
        }
        const Binding& x = b.buffers[u];
        // a multiple of 4, Metal's rule for a constant buffer's offset on iOS: probe 9o2 measured the ldc reading from
        // the descriptor's address as given at offsets 4, 8 and 120, not rounded to a vec4
        if (x.offset % 4 != 0 || x.offset > x.buffer->length()) {
            return refuse(why, name() + ": buffer " + n(u) + ": offset " + n(x.offset) + " is not a multiple of 4 inside it");
        }
        const uint64_t vec4s = (x.buffer->length() - x.offset + 15) / 16;
        uint32_t d[2];
        uboDescriptor(x.buffer->gpuAddress() + x.offset, uint32_t(std::min<uint64_t>(vec4s, kUboMaxVec4)), d);
        out->push_back(d[0]);
        out->push_back(d[1]);
    }
    return true;
}

// The 3D pipeline's IBO table: ONE for every graphics stage (SP_IBO, loaded into SB6_IBO; turnip loads "one packet for
// all graphics stages", tu_pipeline.cc:180-185), so a device buffer the VS and the FS both address at a Metal index must
// be the same binding in both. Each slot below the stages' SSBO counts is a buffer view over the bound buffer past its
// offset (compute's bufferIbo, 32-bit elements), every one of them bound; the table sits in the pass's kTableVsAt part.
constexpr uint32_t kGfxIboAt = kTableVsAt;
static_assert(kMaxGfxIbos >= kMaxVertexBuffers, "the table holds an IBO per Metal buffer index");

struct GfxIbos {
    uint32_t count = 0;
    uint32_t words[kMaxGfxIbos][16] = {};
};

// The storage descriptor of the texture bound at Metal index I for a stage that stores through it as an image (a
// write or read_write [[texture(i)]]), under the conditions compute.cpp's boundTexture requires of a kernel's: a 2D,
// 2D-array or 3D texture shaped as the function addresses it, of the element it declares, not compressed, made with
// the usage the access needs. Refused by name otherwise.
bool imageDescriptor(const Stage& s, const Bindings& b, uint32_t i, TexConst* out, std::string* why) {
    const KernelTexture& t = s.k.textures[i];
    const std::string who = std::string(stageName(s));
    if (i >= b.textures.size() || b.textures[i] == nullptr) {
        return refuse(why, who + ": no texture bound at index " + n(i) + " (it stores through it as an image)");
    }
    const Texture* tex = b.textures[i];
    const bool storable = tex->type() == TextureType::k2D || tex->type() == TextureType::k2DArray || tex->type() == TextureType::k3D;
    if (!storable || !tex->isShaped(t)) {
        return refuse(why, who + " stores through texture " + n(i) + " as an image of another shape than the texture bound (type " + n(uint32_t(tex->type())) +
                               "): an image is 2D, 2D-array or 3D and is addressed as itself");
    }
    if (t.element != tex->info().element) {
        return refuse(why, who + " stores through texture " + n(i) + " as an image of another element type than " + tex->info().name);
    }
    if (tex->compressed()) {
        return refuse(why, who + " stores through texture " + n(i) + " as an image, and it is compressed: an image is loaded and stored through linear rows alone on this GPU");
    }
    if (t.write && (tex->usage() & kTextureUsageWrite) == 0) {
        return refuse(why, "texture " + n(i) + " was made without shader-write usage; " + who + " writes it");
    }
    if (t.read && (tex->usage() & kTextureUsageRead) == 0) {
        return refuse(why, "texture " + n(i) + " was made without shader-read usage; " + who + " loads from it");
    }
    *out = tex->storageDescriptor();
    return true;
}

// An image the draw stores through (or loads from) must not lie over memory the same draw renders into (a colour or the
// depth attachment: the CCU) or samples (the UCHE): the two caches are not coherent in sysmem. Refused by name.
bool imageAliases(const Program& program, const RenderPass& pass, const Bindings& vsb, const Bindings& fsb, std::string* why) {
    for (const auto& [s, b] : {std::pair<const Stage*, const Bindings*>{&program.vs, &vsb}, {&program.fs, &fsb}}) {
        for (uint32_t i = 0; i < kMaxTextureSlots && i < b->textures.size(); i++) {
            const Texture* img = b->textures[i];
            if (img == nullptr || s->k.textures[i].kind != kTexImage) continue;
            for (uint32_t a = 0; a < kMaxColorOutputs; a++) {
                const Texture* t = attachmentOf(pass, a).texture;
                if (t != nullptr && t->memoryKey() == img->memoryKey()) {
                    return refuse(why, std::string(stageName(*s)) + " stores through texture " + n(i) + " as an image over colour attachment " + n(a) +
                                           "'s memory: the CCU and the UCHE are not coherent, an image over a render target is not served");
                }
            }
            if (pass.depth != nullptr && pass.depth->buffer() == img->buffer()) {
                return refuse(why, std::string(stageName(*s)) + " stores through texture " + n(i) + " as an image over the depth attachment's memory: not served");
            }
            for (const auto& [s2, b2] : {std::pair<const Stage*, const Bindings*>{&program.vs, &vsb}, {&program.fs, &fsb}}) {
                for (uint32_t j = 0; j < kMaxTextureSlots && j < b2->textures.size(); j++) {
                    if (s2 == s && j == i) continue;
                    const Texture* t = b2->textures[j];
                    if (t != nullptr && t->memoryKey() == img->memoryKey() && s2->k.textures[j].kind == kTexSampled) {
                        return refuse(why, std::string(stageName(*s)) + " stores through texture " + n(i) + " as an image over the memory of texture " + n(j) + " of " +
                                               stageName(*s2) + " in the same draw: the UCHE and the image path are not coherent, not served");
                    }
                }
            }
        }
    }
    return true;
}

bool gfxIbos(const Stage& vs, const Bindings& vsb, const Stage& fs, const Bindings& fsb, uint32_t fsBase, uint64_t table, GfxIbos* out, std::string* why) {
    const Binding* chosen[kMaxVertexBuffers] = {};
    if (vs.k.numIbos != 0 && fs.k.numIbos != 0 && fsBase < vs.k.numIbos) {
        return refuse(why, std::string(stageName(fs)) + " was compiled with its IBO slots from " + n(fsBase) + ", under the " + n(vs.k.numIbos) +
                               " of " + stageName(vs) + " (device buffers and images): the two stages' slots overlap");
    }
    for (const auto& [s, b] : {std::pair<const Stage*, const Bindings*>{&vs, &vsb}, {&fs, &fsb}}) {
        // the FS was compiled with its [[buffer(n)]] at slot FS_BASE + n (Program::fsIboBase): the slots under it are
        // the VS's, and its own index is the slot less the base
        const uint32_t base = s == &fs ? fsBase : 0;
        for (uint32_t tableSlot = base; tableSlot < s->k.numSsbos; tableSlot++) {
            const uint32_t slot = tableSlot - base;
            if (slot >= b->buffers.size() || b->buffers[slot].buffer == nullptr) {
                // ir3 counts SSBOs by the highest one the function declares, not by the ones it reaches
                // (shader_info.num_ssbos), so an unbound slot may be one no instruction reads, as mask_color_fragment's
                // 1 is. The one that cannot be told from a read is the highest, refused as before; one below it gets
                // turnip's null descriptor (all zeros, tu_descriptor_set.cc's nullDescriptor), which a load reads as 0
                // and a store leaves alone, never another binding's memory.
                if (tableSlot + 1 == s->k.numSsbos) {
                    return refuse(why, std::string(stageName(*s)) + ": no buffer bound at index " + n(slot) + " (a device buffer it addresses)");
                }
                out->count = std::max(out->count, tableSlot + 1);
                continue;
            }
            const Binding& x = b->buffers[slot];
            if (x.offset % 4 != 0 || x.offset >= x.buffer->length()) {
                return refuse(why, std::string(stageName(*s)) + ": buffer " + n(slot) + ": offset " + n(x.offset) + " is not a multiple of 4 inside it");
            }
            if (chosen[tableSlot] != nullptr && (chosen[tableSlot]->buffer != x.buffer || chosen[tableSlot]->offset != x.offset)) {
                return refuse(why, "the vertex and fragment stages bind different device buffers at table slot " + n(tableSlot) +
                                       ": the 3D pipeline has one IBO table for both");
            }
            if (chosen[tableSlot] == nullptr) {
                chosen[tableSlot] = &x;
                const uint64_t elements = (x.buffer->length() - x.offset) / 4;
                if (elements >= (1ull << 30)) {
                    return refuse(why, "buffer " + n(slot) + " is longer than a descriptor counts");
                }
                TexConst d = bufferIbo(x.buffer->gpuAddress() + x.offset, uint32_t(elements));
                memcpy(out->words[tableSlot], d.dword, sizeof d.dword);
            }
            out->count = std::max(out->count, tableSlot + 1);
        }
        // the images: IBO slot numSsbos + the texture index (ir3_image.c:50-52; a fragment stage's numSsbos already
        // holds the base, compileStage), a descriptor of the bound texture; an index below the stage's count the stage
        // does not store through is a hole descriptor (one element of the table's own bytes), never zeros
        if (s->k.numIbos > kMaxGfxIbos) {
            return refuse(why, std::string(stageName(*s)) + ": " + n(s->k.numIbos) + " IBO slots: the 3D table holds " + n(kMaxGfxIbos));
        }
        for (uint32_t tableSlot = s->k.numSsbos; tableSlot < s->k.numIbos; tableSlot++) {
            const uint32_t i = tableSlot - s->k.numSsbos;
            TexConst d;
            if (i < kMaxTextureSlots && s->k.textures[i].kind == kTexImage) {
                if (!imageDescriptor(*s, *b, i, &d, why)) return false;
            } else {
                d = bufferIbo(table + kTableHoleAt, 1);
            }
            memcpy(out->words[tableSlot], d.dword, sizeof d.dword);
            out->count = std::max(out->count, tableSlot + 1);
        }
    }
    return true;
}

// Colour attachment 0's blend as RB_MRT_CONTROL[0] and RB_MRT_BLEND_CONTROL[0] hold it (tu6_emit_blend,
// tu_pipeline.cc:2975-3063): MTLBlendOperation's numbers are VkBlendOp's, which turnip passes through as the opcode
// (tu6_blend_op, tu_util.h:288-291); MTLBlendFactor goes through the table below onto adreno_rb_blend_factor, the
// way tu6_blend_factor maps Vulkan's (tu_util.h:246-271); MTLColorWriteMask's bits run Red 8 .. Alpha 1, the
// component enable's Red 1 .. Alpha 8.
struct BlendWords {
    bool enabled;
    uint32_t mrtControl, mrtBlendControl;
};

bool blendWords(const ColorBlend& b, const FormatInfo& f, BlendWords* out, std::string* why) {
    static const adreno_rb_blend_factor kFactor[] = {
        FACTOR_ZERO, FACTOR_ONE, FACTOR_SRC_COLOR, FACTOR_ONE_MINUS_SRC_COLOR, FACTOR_SRC_ALPHA, FACTOR_ONE_MINUS_SRC_ALPHA,
        FACTOR_DST_COLOR, FACTOR_ONE_MINUS_DST_COLOR, FACTOR_DST_ALPHA, FACTOR_ONE_MINUS_DST_ALPHA, FACTOR_SRC_ALPHA_SATURATE,
        FACTOR_CONSTANT_COLOR, FACTOR_ONE_MINUS_CONSTANT_COLOR, FACTOR_CONSTANT_ALPHA, FACTOR_ONE_MINUS_CONSTANT_ALPHA,
        // 15 to 18, the second source colour of dual-source blending ([[color(0), index(1)]]), as tu6_blend_factor maps them
        FACTOR_SRC1_COLOR, FACTOR_ONE_MINUS_SRC1_COLOR, FACTOR_SRC1_ALPHA, FACTOR_ONE_MINUS_SRC1_ALPHA,
    };
    if (b.writeMask > 0xf) {
        return refuse(why, "a colour write mask of " + n(b.writeMask) + ": MTLColorWriteMask has the four bits Red 8, Green 4, Blue 2, Alpha 1");
    }
    uint32_t components = 0;
    for (uint32_t c = 0; c < 4; c++) {
        if (b.writeMask & (8u >> c)) components |= 1u << c;
    }
    *out = BlendWords{};
    out->enabled = b.enabled;
    out->mrtControl = rbMrtControl(components);
    if (!b.enabled) {
        return true;   // RB_MRT_BLEND_CONTROL 0 as turnip writes it for an attachment that does not blend
    }
    if (f.element != kElemFloat) {
        return refuse(why, std::string("blending into ") + f.name + ": an integer format has no blend (Metal refuses the pipeline too)");
    }
    const uint32_t factors[4] = {b.srcRgb, b.dstRgb, b.srcAlpha, b.dstAlpha};
    static const char* const kWhich[4] = {"source RGB", "destination RGB", "source alpha", "destination alpha"};
    for (int i = 0; i < 4; i++) {
        if (factors[i] > 18) {
            return refuse(why, std::string("the ") + kWhich[i] + " blend factor " + n(factors[i]) + ": MTLBlendFactor runs 0 to 18");
        }
    }
    if (b.rgbOp > 4 || b.alphaOp > 4) {
        return refuse(why, "blend operation " + n(b.rgbOp > 4 ? b.rgbOp : b.alphaOp) + ": MTLBlendOperation runs Add 0 to Max 4");
    }
    out->mrtControl |= A6XX_RB_MRT_CONTROL_BLEND | A6XX_RB_MRT_CONTROL_BLEND2;
    out->mrtBlendControl = A6XX_RB_MRT_BLEND_CONTROL_RGB_SRC_FACTOR(kFactor[b.srcRgb]) |
                           A6XX_RB_MRT_BLEND_CONTROL_RGB_BLEND_OPCODE(a3xx_rb_blend_opcode(b.rgbOp)) |
                           A6XX_RB_MRT_BLEND_CONTROL_RGB_DEST_FACTOR(kFactor[b.dstRgb]) |
                           A6XX_RB_MRT_BLEND_CONTROL_ALPHA_SRC_FACTOR(kFactor[b.srcAlpha]) |
                           A6XX_RB_MRT_BLEND_CONTROL_ALPHA_BLEND_OPCODE(a3xx_rb_blend_opcode(b.alphaOp)) |
                           A6XX_RB_MRT_BLEND_CONTROL_ALPHA_DEST_FACTOR(kFactor[b.dstAlpha]);
    return true;
}

// The fill itself, between the pass begin and the draw state (clear_sysmem_attachment, tu_clear_blit.cc:4402-4444,
// with r2d_setup_common :455-521, r2d_coords :145-163, r2d_clear_value, r2d_dst :396-413, r2d_run :551-570): the
// render area is the whole target, as a Metal Clear covers the attachment whatever the scissor. Then what
// tu_clear_sysmem_attachment does after it (:4480-4489): the colour CCU cleaned (PC_CCU_FLUSH_COLOR_TS in the
// 4-word form, waited for, as the tail does it) and invalidated, a WFI -- so that the draw's colour writes, which go
// through the same CCU, start after the fill landed.
void fillStream(pm4::Stream& stream, const Texture& target, const ClearWords& c, a6xx_tile_mode tile, uint32_t level = 0, uint32_t slice = 0) {
    const FormatInfo& f = target.info();
    const TextureLevel L = target.level(level);
    // (a multisample target is filled as the wider texture its memory is: every sample of every pixel the colour. A tiled
    // one -- a multisample depth -- whole rows of its pitch and its rows to 16: the fill is one value, so covering every
    // byte of the layout is right however its tiles order the samples)
    const bool wholeLayout = tile != TILE6_LINEAR && target.samples() > 1;
    const uint32_t W = wholeLayout ? uint32_t(L.pitch / f.bytesPerPixel) : L.width * target.samples();
    const uint32_t H = wholeLayout ? (L.height + 15) / 16 * 16 : L.height;
    const uint64_t at = target.levelAddress(level) + (slice != 0 ? uint64_t(slice) * target.sliceBytes() : 0);
    const uint32_t blit = rb2dBlitCntlClear(colorFmt(f), c.ifmt);
    reg(stream, REG_A6XX_RB_2D_UNKNOWN_8C01, 0);
    reg(stream, REG_A6XX_RB_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_GRAS_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_SP_2D_DST_FORMAT, sp2dDstFormat(colorFmt(f), f.element == kElemInt, f.element == kElemUint, f.srgb));
    regs(stream, REG_A6XX_GRAS_2D_DST_TL, {regXY(0, 0), regXY(W - 1, H - 1)});
    regs(stream, REG_A6XX_RB_2D_SRC_SOLID_C0, {c.value[0], c.value[1], c.value[2], c.value[3]});
    if (target.compressed()) {
        // a UBWC target filled as turnip clears one in sysmem (clear_sysmem_attachment through r2d_dst, tu_clear_blit.cc:
        // 396-413, over fdl6_view_init's RB_2D_DST_INFO): TILE6_3, WZYX, FLAGS, and its flag buffer, which the 2D engine
        // writes with the data
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(colorFmt(f), TILE6_3, WZYX, f.srgb) | A6XX_RB_2D_DST_INFO_FLAGS, uint32_t(at), uint32_t(at >> 32),
                                                A6XX_RB_2D_DST_PITCH(uint32_t(L.pitch))});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {uint32_t(target.flagAddress()), uint32_t(target.flagAddress() >> 32), A6XX_RB_2D_DST_FLAGS_PITCH(target.flagPitch())});
    } else {
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(colorFmt(f), tile, f.swap, f.srgb), uint32_t(at), uint32_t(at >> 32), A6XX_RB_2D_DST_PITCH(uint32_t(L.pitch))});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {0, 0, 0});
    }
    command1(stream, CP_BLIT, cpBlit0(BLIT_OP_SCALE));
}

void clearStream(pm4::Stream& stream, const Texture& target, const ClearWords& c, uint64_t ts, uint32_t level = 0, uint32_t slice = 0) {
    fillStream(stream, target, c, TILE6_LINEAR, level, slice);
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, ts, kClearFlushValue, false);
    waitForWord(stream, ts, kClearFlushValue);
    event(stream, PC_CCU_INVALIDATE_COLOR);
    stream.waitForIdle();
}

// A depth Clear: the same fill into the depth texture as Z32_FLOAT and Z16_UNORM are cleared (r2d_clear_value's R2D_FLOAT32
// branch for both, format_to_ifmt too: the float's bits in SOLID_C0 and the 2D engine converts to the destination's
// FMT6_16_UNORM, or stores them as FMT6_32_FLOAT; TILE6_3 as the image is laid out), then what
// tu_clear_sysmem_attachment does after a depth clear (tu_clear_blit.cc:4480-4483): the colour CCU cleaned -- the 2D
// engine writes through it -- and the depth CCU cleaned and invalidated, so the draw's depth test reads the fill
void depthClearStream(pm4::Stream& stream, const Texture& depth, double clearDepth, uint64_t table, uint32_t level = 0, uint32_t slice = 0) {
    ClearWords c{};
    c.ifmt = R2D_FLOAT32;
    c.value[0] = fui(float(clearDepth));
    fillStream(stream, depth, c, TILE6_3, level, slice);
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableDepthClearFlushAt, kDepthClearFlushValue, false);
    waitForWord(stream, table + kTableDepthClearFlushAt, kDepthClearFlushValue);
    eventTimestamp(stream, PC_CCU_FLUSH_DEPTH_TS, table + kTableDepthClearDepthFlushAt, kDepthClearDepthFlushValue, false);
    waitForWord(stream, table + kTableDepthClearDepthFlushAt, kDepthClearDepthFlushValue);
    event(stream, PC_CCU_INVALIDATE_DEPTH);
    stream.waitForIdle();
}

// A stencil Clear: the S8 plane filled as an 8-bit integer image (r2d_clear_value's S8_UINT branch: the value in
// SOLID_C0, FMT6_8_UINT through R2D_INT8, TILE6_3 as the plane is laid out), then the colour CCU and the depth CCU
// cleaned -- the depth CCU holds stencil -- and the depth one invalidated, as depthClearStream does
void stencilClearStream(pm4::Stream& stream, const Texture& t, uint32_t value, uint64_t table) {
    const uint32_t W = t.width(), H = t.height();
    const uint32_t blit = rb2dBlitCntlClear(FMT6_8_UINT, R2D_INT8);
    const uint64_t at = t.gpuAddress() + t.stencilOffset();
    reg(stream, REG_A6XX_RB_2D_UNKNOWN_8C01, 0);
    reg(stream, REG_A6XX_RB_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_GRAS_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_SP_2D_DST_FORMAT, sp2dDstFormat(FMT6_8_UINT, false, true, false));
    regs(stream, REG_A6XX_GRAS_2D_DST_TL, {regXY(0, 0), regXY(W - 1, H - 1)});
    regs(stream, REG_A6XX_RB_2D_SRC_SOLID_C0, {value & 0xffu, 0, 0, 0});
    regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(FMT6_8_UINT, TILE6_3, WZYX, false), uint32_t(at), uint32_t(at >> 32), A6XX_RB_2D_DST_PITCH(uint32_t(t.stencilPitch()))});
    regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {0, 0, 0});
    command1(stream, CP_BLIT, cpBlit0(BLIT_OP_SCALE));
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableStencilClearFlushAt, kStencilClearFlushValue, false);
    waitForWord(stream, table + kTableStencilClearFlushAt, kStencilClearFlushValue);
    eventTimestamp(stream, PC_CCU_FLUSH_DEPTH_TS, table + kTableStencilClearDepthFlushAt, kStencilClearDepthFlushValue, false);
    waitForWord(stream, table + kTableStencilClearDepthFlushAt, kStencilClearDepthFlushValue);
    event(stream, PC_CCU_INVALIDATE_DEPTH);
    stream.waitForIdle();
}

// the depth attachment's Clear and the stencil attachment's, each when asked for (tu_clear_sysmem_attachment, each aspect in turn)
void zsClears(pm4::Stream& stream, const RenderPass& pass, uint64_t table) {
    if (pass.depth != nullptr && pass.depthLoad == LoadAction::kClear) {
        depthClearStream(stream, *pass.depth, pass.clearDepth, table, pass.depthLevel, pass.depthSlice);
    }
    if (pass.stencil != nullptr && pass.stencilLoad == LoadAction::kClear) {
        stencilClearStream(stream, *pass.stencil, pass.clearStencil, table);
    }
}

// gl_frag_result / gl_varying_slot numbers the Stage tables carry (Mesa shader_enums.h:987): FRAG_RESULT_DATA0 is 4
constexpr uint8_t kFragResultData0 = 4;


// the table word attachment I's Clear waits on (render.hpp: kTableMoreClearFlushAt says why each has its own)
uint64_t clearFlushAt(uint64_t table, uint32_t i) { return table + (i == 0 ? kTableClearFlushAt : kTableMoreClearFlushAt + 4 * (i - 1)); }

// The colour targets and the pass's actions, for a draw and for a pass with no draw alike; the colour of a Clear is
// packed apart (clearWords), since only a Clear has one. Every attachment set is held to the same rules, and those past
// 0 to attachment 0's size: the window is one rectangle for all of them.
bool checkTarget(const RenderPass& pass, std::string* why) {
    if (firstAttachment(pass) == nullptr) {
        return refuse(why, "a render pass with no attachment at all: nothing to draw into");
    }
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture == nullptr) continue;
        const Texture& t = *a.texture;
        const FormatInfo& f = t.info();
        // (attachment 0's sentences are the ones a single target always had; a later one's name its index)
        // (made when a sentence needs them: three strings of 20 characters or more are three allocations, for each attachment of each draw)
        const auto which = [&] { return "colour attachment " + n(i); };
        const auto of = [&] { return i == 0 ? std::string() : " of " + which(); };
        const auto at = [&] { return i == 0 ? std::string() : which() + ": "; };
        if ((t.usage() & kTextureUsageRenderTarget) == 0) {
            return refuse(why, "the " + n(t.width()) + " x " + n(t.height()) + " " + f.name + " texture" + of() +
                                   " was made without render-target usage (MTLTextureUsageRenderTarget, 4); a draw needs it");
        }
        if (t.type() != TextureType::k2D && t.type() != TextureType::k2DMultisample && t.type() != TextureType::k2DArray && t.type() != TextureType::kCube &&
            t.type() != TextureType::k3D && t.type() != TextureType::kCubeArray) {
            return refuse(why, at() + "a colour attachment of texture type " + n(uint32_t(t.type())) +
                                   ": 2D (2), 2D multisample (4), a 2D array's layer (3), a cube's or cube array's face (5, 6) and a 3D texture's plane (7) are served");
        }
        // a slice of a 2D array, a cube (array) or a 3D texture (Texture::depth() counts them all: layers, faces, planes)
        const uint32_t slices = (t.type() == TextureType::k2DArray || t.type() == TextureType::kCube || t.type() == TextureType::kCubeArray ||
                                 t.type() == TextureType::k3D) ? t.depth() : 1;
        if (a.slice >= slices) {
            return refuse(why, at() + "slice " + n(a.slice) + " of a texture of " + n(slices));
        }
        if (!rbMrtPitchValid(uint32_t(t.bytesPerRow())) || t.backingBytes() >= (1ull << 32)) {
            return refuse(why, at() + "the target's pitch of " + n(t.bytesPerRow()) + " bytes or its " + n(t.backingBytes()) +
                                   " bytes do not fit RB_MRT_PITCH / RB_MRT_ARRAY_PITCH");
        }
        if (a.load != LoadAction::kLoad && a.load != LoadAction::kDontCare && a.load != LoadAction::kClear) {
            return refuse(why, at() + "load action " + n(uint32_t(a.load)) + ": MTLLoadAction is DontCare (0), Load (1) or Clear (2)");
        }
        // DontCare is served as a Store: in sysmem the RB writes the target's memory as it draws, and what DontCare
        // allows -- the contents undefined after the pass -- includes keeping them
        if (a.store != StoreAction::kStore && a.store != StoreAction::kDontCare) {
            return refuse(why, at() + "store action " + n(uint32_t(a.store)) + ": Store (1) and DontCare (0) are served");
        }
        if (f.depth) {
            return refuse(why, std::string("a ") + f.name + " texture as " + which() + ": a depth format is the depth attachment's");
        }
        if (a.level >= t.levels()) {
            return refuse(why, which() + " names mip level " + n(a.level) + " of a texture of " + n(t.levels()));
        }
        if (t.samples() != firstAttachment(pass)->samples()) {
            return refuse(why, which() + " has " + n(t.samples()) + " sample(s) beside another attachment's " + n(firstAttachment(pass)->samples()) +
                                   ": a pass's attachments share one sample count");
        }
        // (attachments of different sizes are Metal's to allow: the window is the smallest of them, windowOf below)
    }
    if (pass.depth != nullptr) {
        const Texture& d = *pass.depth;
        if (!d.info().depth) {
            return refuse(why, std::string("a ") + d.info().name + " texture as the depth attachment: Depth32Float (252) and Depth16Unorm (250) are served");
        }
        if (d.samples() != firstAttachment(pass)->samples()) {
            return refuse(why, "a depth attachment of " + n(d.samples()) + " sample(s) beside colour of " + n(firstAttachment(pass)->samples()) +
                                   ": a pass's attachments share one sample count");
        }
        if ((d.usage() & kTextureUsageRenderTarget) == 0) {
            return refuse(why, "the depth texture was made without render-target usage (MTLTextureUsageRenderTarget, 4)");
        }
        const Attachment c = attachmentOf(pass, 0).texture != nullptr ? attachmentOf(pass, 0) : Attachment{nullptr, 0, LoadAction::kLoad, StoreAction::kStore, nullptr, 0};
        if (pass.depthLevel >= d.levels()) {
            return refuse(why, "the depth attachment names mip level " + n(pass.depthLevel) + " of a texture of " + n(d.levels()));
        }
        const TextureLevel DL = d.level(pass.depthLevel);
        // a depth larger than the colour is drawn in the colour's window (windowOf: the smallest attachment): Metal's
        // validation asks for one size, and sokol hands Apple's Metal a level-0 depth beside a smaller colour level
        // (its depth attachment never names a level), which Apple's GPUs draw. A smaller depth would leave pixels of
        // the window without one.
        if (c.texture != nullptr && (DL.width < c.texture->level(c.level).width || DL.height < c.texture->level(c.level).height)) {
            return refuse(why, "a " + n(DL.width) + " x " + n(DL.height) + " depth attachment (level " + n(pass.depthLevel) + ") beside a " +
                                   n(c.texture->level(c.level).width) + " x " + n(c.texture->level(c.level).height) + " colour attachment (level " + n(c.level) +
                                   "): a depth attachment smaller than the colour leaves pixels without one");
        }
        if ((d.bytesPerRow() >> A6XX_RB_DEPTH_BUFFER_PITCH__SCALE) > A6XX_RB_DEPTH_BUFFER_PITCH__MASK || d.buffer()->length() >= (1ull << 32)) {
            return refuse(why, "the depth texture's pitch of " + n(d.bytesPerRow()) + " bytes or its " + n(d.buffer()->length()) +
                                   " bytes do not fit RB_DEPTH_BUFFER_PITCH / ARRAY_PITCH");
        }
        // (a depth array's layer, one of its own; anything else has the one)
        const uint32_t depthLayers = d.type() == TextureType::k2DArray ? d.depth() : 1;
        if (pass.depthSlice >= depthLayers) {
            return refuse(why, "depth slice " + n(pass.depthSlice) + " of a depth texture of " + n(depthLayers) + " layer(s)");
        }
        if (pass.depthLoad != LoadAction::kLoad && pass.depthLoad != LoadAction::kDontCare && pass.depthLoad != LoadAction::kClear) {
            return refuse(why, "depth load action " + n(uint32_t(pass.depthLoad)) + ": MTLLoadAction is DontCare (0), Load (1) or Clear (2)");
        }
        if (pass.depthStore != StoreAction::kStore && pass.depthStore != StoreAction::kDontCare) {
            return refuse(why, "depth store action " + n(uint32_t(pass.depthStore)) + ": DontCare (0) and Store (1) are served");
        }
        if (pass.depthLoad == LoadAction::kClear && !(pass.clearDepth >= 0.0 && pass.clearDepth <= 1.0)) {
            return refuse(why, "a clear depth of " + std::to_string(pass.clearDepth) + ": Metal's clearDepth is 0 to 1");
        }
    }
    if (pass.stencil != nullptr) {
        if (pass.stencil != pass.depth || !pass.stencil->info().stencil) {
            return refuse(why, "a stencil attachment that is not the depth attachment's own Depth32Float_Stencil8 texture: the S8 plane of that one texture is what is served");
        }
        if (pass.stencilLoad != LoadAction::kLoad && pass.stencilLoad != LoadAction::kDontCare && pass.stencilLoad != LoadAction::kClear) {
            return refuse(why, "stencil load action " + n(uint32_t(pass.stencilLoad)) + ": MTLLoadAction is DontCare (0), Load (1) or Clear (2)");
        }
        if (pass.stencilStore != StoreAction::kStore && pass.stencilStore != StoreAction::kDontCare) {
            return refuse(why, "stencil store action " + n(uint32_t(pass.stencilStore)) + ": DontCare (0) and Store (1) are served");
        }
    }
    return true;
}

// the Clear words of every set attachment that asks for a Clear (the rest left zero)
bool clearsOf(const RenderPass& pass, ClearWords out[kMaxColorOutputs], std::string* why) {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        out[i] = ClearWords{};
        if (a.texture != nullptr && a.load == LoadAction::kClear && !clearWords(a.texture->info(), a.clearColor, &out[i], why)) {
            return i == 0 ? false : refuse(why, "colour attachment " + n(i) + ": " + *why);
        }
    }
    return true;
}

bool anyColorClear(const RenderPass& pass) {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture != nullptr && a.load == LoadAction::kClear) return true;
    }
    return false;
}

// the fills, attachment by attachment as turnip clears them (tu_clear_sysmem_attachment per attachment), each waited for
// on its own word
void clearAll(pm4::Stream& stream, const RenderPass& pass, const ClearWords c[kMaxColorOutputs], uint64_t table, uint32_t skip = 0) {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture != nullptr && a.load == LoadAction::kClear && !((skip >> i) & 1)) clearStream(stream, *a.texture, c[i], clearFlushAt(table, i), a.level, a.slice);
    }
}

// the table's words the stream addresses, zeroed before the GPU sees them
void tableStart(uint8_t* tableCpu) {
    memset(tableCpu + kTableTimestampsAt, 0, kTableZeroedBytes);   // the tail's and the clears' values: 0 until the events write them
    writeBorderColors(tableCpu + kTableBorderColorAt);     // the entries a sampler's BCOLOR names (the batch start points the TP here)
    memset(tableCpu + kTableHoleAt, 0, 64);
}

// steps 1 to 3 of a pass: the batch start, the CCU set to sysmem, the pass begin -- what a draw and a Clear without a
// draw both need before the 2D engine or the 3D pipe writes the target
void passStart(pm4::Stream& stream, uint32_t W, uint32_t H, uint64_t table, const Options& o) {
    // 1. batch start: fd6_emit_restore (fd6_emit.cc:1090-1160) with turnip's tu6_init_hw as the second witness
    // (tu_cmd_buffer.cc:1584-1660): CP_SET_MODE 0; the three invalidates (fd6_cache_inv, fd6_emit.h:271-276; turnip's A6XX
    // path has CACHE_INVALIDATE alone, the kernel already emits both CCU invalidates per submit); HLSQ_INVALIDATE_CMD;
    // a WFI; the static tables a6xx.hpp documents, in Gallium's order; CP_SET_DRAW_STATE disable-all (no state
    // group is left pending by a previous owner of the GPU, and r3d needs none active: tu_clear_blit.cc:3960-3967); the
    // 32 VFD_FETCH sizes zeroed so a stale BASE is never fetched; the two border colour bases at the table's zero entry.
    // Where the two witnesses' tables differ the table keeps fd6's (SP_FLOAT_CNTL F16_NO_INF, GRAS_UNKNOWN_8110 2);
    // both are --bisect items the lead must run.
    if (o.batchStart) {
        command1(stream, CP_SET_MODE, 0);
        event(stream, PC_CCU_INVALIDATE_COLOR);
        event(stream, PC_CCU_INVALIDATE_DEPTH);
        event(stream, CACHE_INVALIDATE);
        reg(stream, REG_A6XX_HLSQ_INVALIDATE_CMD, hlsqInvalidateCmdAll());
        stream.waitForIdle();
        for (const RegWrite& w : kStaticState) reg(stream, w.reg, w.value);
        {
            uint32_t w[3] = {setDrawState0(0, CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS, 0), 0, 0};
            stream.packet(CP_SET_DRAW_STATE, w, 3);
        }
        for (const RegWrite& w : kStaticStateAfterDrawState) reg(stream, w.reg, w.value);
        for (uint32_t i = 0; i < kVfdFetchCount; i++) reg(stream, vfdFetchSize(i), 0);
        reg64(stream, REG_A6XX_SP_TP_BORDER_COLOR_BASE_ADDR, table + kTableBorderColorAt);
        reg64(stream, REG_A6XX_SP_PS_TP_BORDER_COLOR_BASE_ADDR, table + kTableBorderColorAt);
        for (const RegWrite& w : kStaticStateTail) reg(stream, w.reg, w.value);
    }
    // 2. RB_CCU_CNTL for sysmem after a WFI ("isn't pipelined", tu_cmd_buffer.cc:373-377; fd6_emit.cc:828 "early a6xx
    // needed this"): 0x10000000 in both witnesses (rbCcuCntlSysmem); bit 2, CONCURRENT_RESOLVE, is what hakios's kernel
    // wrote at boot (hakios.adreno.c:2904) and Mesa never sets for this chip -- the switch is the bisect's
    if (o.ccuCntl) {
        stream.waitForIdle();
        reg(stream, REG_A6XX_RB_CCU_CNTL, rbCcuCntlSysmem() | (o.ccuConcurrentResolve ? A6XX_RB_CCU_CNTL_CONCURRENT_RESOLVE : 0u));
    }
    // fd6's LRZ_FLUSH at the start of a sysmem pass (fd6_gmem.cc:2001); turnip has none here. Under lrzOff with the LRZ
    // registers below, since it is the LRZ it flushes
    if (o.lrzOff) {
        event(stream, LRZ_FLUSH);
    }
    // 3. pass begin (tu6_sysmem_render_begin, tu_cmd_buffer.cc:2093-2142; fd6_emit_sysmem_prep, fd6_gmem.cc:2020-2056):
    // the window scissor is the whole target (BR inclusive: tu6_emit_window_scissor :736-747), GRAS_2D_RESOLVE_CNTL_1/2
    // beside it (:745-746), the four A6XX window offsets 0 (set_window_offset, fd6_gmem.cc:1223-1235; turnip's
    // A7XX_SP_PS_2D_WINDOW_OFFSET is not copied), GRAS/RB_BIN_CONTROL with BUFFERS_IN_SYSMEM and no bins (0x00c00000 as
    // fd6 and r3d; 0x03c00000 with turnip's LRZ feedback mask under binControlLrzFeedback), RB_BIN_CONTROL2 0, the
    // RM6_DIRECT_RENDER marker, CP_SKIP_IB2_ENABLE_GLOBAL 0, CP_SET_VISIBILITY_OVERRIDE 1 (what makes a draw without a
    // visibility stream legal), CP_SET_MODE 0. VPC_SO_DISABLE stays at the static table's 1 (turnip's; fd6 writes 0
    // here, fd6_gmem.cc:2053): not switchable in render::Options, named for the lead.
    if (o.passBegin) {
        regs(stream, REG_A6XX_GRAS_SC_WINDOW_SCISSOR_TL, {regXY(0, 0), regXY(W - 1, H - 1)});
        regs(stream, REG_A6XX_GRAS_2D_RESOLVE_CNTL_1, {regXY(0, 0), regXY(W - 1, H - 1)});
        reg(stream, REG_A6XX_RB_WINDOW_OFFSET, regXY(0, 0));
        reg(stream, REG_A6XX_RB_WINDOW_OFFSET2, regXY(0, 0));
        reg(stream, REG_A6XX_SP_WINDOW_OFFSET, regXY(0, 0));
        reg(stream, REG_A6XX_SP_TP_WINDOW_OFFSET, regXY(0, 0));
        reg(stream, REG_A6XX_GRAS_BIN_CONTROL, binControlSysmem(o.binControlLrzFeedback));
        reg(stream, REG_A6XX_RB_BIN_CONTROL, binControlSysmem(o.binControlLrzFeedback));
        reg(stream, REG_A6XX_RB_BIN_CONTROL2, 0);
    }
    if (o.marker) {
        command1(stream, CP_SET_MARKER, setMarker0(RM6_DIRECT_RENDER));
    }
    if (o.passBegin) {
        command1(stream, CP_SKIP_IB2_ENABLE_GLOBAL, 0);
        command1(stream, CP_SET_VISIBILITY_OVERRIDE, 1);
        command1(stream, CP_SET_MODE, 0);
    }
}

std::atomic<unsigned> gTailIdles{0}, gTailFlushes{0}, gTailWaits{0};

void passTail(pm4::Stream& stream, uint64_t table, const Options& o, bool depth = false) {
    // 19. the tail: a WFI (as compute's), then what puts the colour in memory -- PC_CCU_FLUSH_COLOR_TS as a 4-word event
    // writing 1 (turnip's form, tu_cmd_buffer.cc:48-70, with a value where turnip writes a dummy) and a wait for it
    // (neither witness waits: both let the kernel's fence follow; the kernel's own fence here has no CCU flush,
    // hakios.adreno.c:3496-3516, so the wait is cheap insurance); LRZ_FLUSH as both witnesses end a pass (tu_lrz.cc:465,
    // fd6_gmem.cc:2114); RB_DONE_TS only under tailRbDone (in neither witness's render end); CACHE_FLUSH_TS writing 2 and
    // CP_WAIT_MEM_GTE for it, compute's measured tail
    // (metal_pass_sync 2: no wait for idle first, the flush events being behind the draws in the pipeline already)
    if (o.tailSync < 2) {
        stream.waitForIdle();
        gTailIdles++;
    }
    {
        const uint64_t ts = table + kTableTimestampsAt;
        if (o.tailCcuFlush) {
            eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, ts, 1, o.tailTimestampBit);
            waitForWord(stream, ts, 1);
            gTailFlushes++;
            gTailWaits++;
        }
        // with a depth attachment its CCU too (tu6_emit_flushes' FD_CCU_CLEAN_DEPTH, the 4-word PC_CCU_FLUSH_DEPTH_TS on
        // A6XX): every draw is a pass of its own here, so the next draw's depth test must find this one's depth in memory
        if (depth && o.tailDepthFlush) {
            eventTimestamp(stream, PC_CCU_FLUSH_DEPTH_TS, table + kTableDepthFlushAt, kDepthFlushValue, false);
            waitForWord(stream, table + kTableDepthFlushAt, kDepthFlushValue);
            gTailFlushes++;
            gTailWaits++;
        }
        if (o.tailLrzFlush) {
            event(stream, LRZ_FLUSH);
        }
        if (o.tailRbDone) {
            eventTimestamp(stream, RB_DONE_TS, ts + 8, 3, o.tailTimestampBit);
            waitForWord(stream, ts + 8, 3);
        }
        if (o.tailCacheFlush && (o.tailSync == 0 || o.tailKeepCacheFlush)) {
            eventTimestamp(stream, CACHE_FLUSH_TS, ts + 4, 2, o.tailTimestampBit);
            waitForWordAtLeast(stream, ts + 4, 2);
            gTailFlushes++;
            gTailWaits++;
        }
    }
}

}  // namespace

void setGlass(unsigned lodQuarters, bool nearMip) {
    gGlassLod88 = lodQuarters * 64;   // (quarters of a level: 256 is one)
    gGlassNearMip = nearMip;
}

void tailCounts(unsigned* idles, unsigned* flushes, unsigned* waits) {
    *idles = gTailIdles.exchange(0);
    *flushes = gTailFlushes.exchange(0);
    *waits = gTailWaits.exchange(0);
}

namespace {
// A draw, either WHOLE (its own pass: the batch start, the pass begin, the clears, the draw, the tail) or inside a pass
// encodeBegin opened (the draw's state and the draw alone: TABLE is then the draw's own, holding only its descriptors;
// the pass's table, which the batch start pointed the border colours at and the tail writes, is the pass's)
bool encodeDraw(pm4::Stream& stream, const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings,
                const Bindings& fsBindings, uint64_t vsProgram, uint64_t fsProgram, uint64_t table, uint8_t* tableCpu, std::string* why,
                const Options& o, bool whole, const GmemPlan* gmem = nullptr, bool afterFetch = false, GroupCache* grp = nullptr) {
    phase::Clock clk;
    const Stage& vs = program.vs;
    // A [[color(n)]] the pass has no attachment n for is written nowhere: Metal leaves that pipeline slot's format Invalid
    // and discards the output (CoreAnimation's fixed_frag_lph_cpf writes three into passes of one). The stage is drawn
    // as if it did not write it -- no register for the slot, RB_MRT_CONTROL 0 -- which is the slot nothing writes.
    // (a copy of the stage, 1.4 KB, only for the draw that changes it: most pass has an attachment for every output)
    std::optional<Stage> fsDrawn;
    // (a dual-source stage's second colour is the blend's second source, not attachment 1's: it is kept)
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (i == 1 && program.fs.dualSrcBlend) continue;
        // (a dead one too -- GmemPlan::dead, Options::deadMrt: its output is written nowhere, as for a slot with no attachment)
        if (program.fs.colorRegid[i] != kRegidNone && (attachmentOf(pass, i).texture == nullptr || ((o.deadMrt >> i) & 1))) {
            if (!fsDrawn) fsDrawn = program.fs;
            fsDrawn->colorRegid[i] = kRegidNone;
        }
    }
    const Stage& fs = fsDrawn ? *fsDrawn : program.fs;
    // --- the two stages ---
    if (vs.kind != kStageVertex) {
        return refuse(why, std::string(stageName(vs)) + " is not a vertex stage");
    }
    if (fs.kind != kStageFragment) {
        return refuse(why, std::string(stageName(fs)) + " is not a fragment stage");
    }
    if (!checkStage(vs, why) || !checkStage(fs, why)) {
        return false;
    }
    // (the groups of register state a pass tracks, render.hpp GroupCache: with no cache every group is encoded, into STREAM;
    // with one, a group is encoded only when the cache has no words for its key, into the cache's out[G])
    // Each tracked group's words go into the stream where its registers always were, behind the draw's HLSQ invalidate and the loads
    // before them (done()); a group not tracked (the mask) is encoded whole into the stream as before (sinkOf is the stream).
    auto tracked = [&](Group g) { return grp != nullptr && ((grp->mask >> g) & 1) != 0; };
    auto sinkOf = [&](Group g) -> pm4::Stream& { return tracked(g) ? grp->out[g] : stream; };
    auto ask = [&](Group g, bool withProgram, const void* key, size_t n) { return !tracked(g) || grp->need(g, withProgram, key, n); };
    auto done = [&](Group g) { if (tracked(g)) grp->emitOne(g, stream); };
    const bool gPass = ask(kGroupPass, true, nullptr, 0);
    const bool gLink = ask(kGroupLink, true, nullptr, 0);
    // each stage's pushed constant ranges out of its own [[buffer(n)]] table (Metal's setVertexBuffer / setFragmentBuffer)
    // (each thread's own vectors, emptied here and kept: made anew, they were an allocation or two a draw)
    clk.mark(phase::kStage);
    thread_local PushedRanges vsRanges, fsRanges;
    vsRanges.clear();
    fsRanges.clear();
    if (!pushedRanges(vs, vsBindings, &vsRanges, why) || !pushedRanges(fs, fsBindings, &fsRanges, why)) {
        return false;
    }
    {
        uint32_t copyAt = kConstCopyAt;
        if (!placeCopies(&vsRanges, &copyAt, vs, why) || !placeCopies(&fsRanges, &copyAt, fs, why)) return false;
    }
    if (vs.k.constlen + fs.k.constlen > kMaxConstPipeline) {
        // ir3_compiler.c:185-188 max_const_pipeline = 512 vec4 for gen 6; ir3_trim_constlen (tu_pipeline.cc:2207) trims
        // a pipeline over it, here the sum is refused instead
        return refuse(why, "the two stages need " + n(vs.k.constlen + fs.k.constlen) + " vec4 of constants together (" + n(vs.k.constlen) + " + " +
                               n(fs.k.constlen) + "): the pipeline has " + n(kMaxConstPipeline) + " (ir3_compiler.c max_const_pipeline)");
    }
    // the VS's [[stage_in]] attributes through the pipeline's vertex descriptor and the VS's own [[buffer(n)]] table
    static thread_local VertexFetch fetchStorage;   // (one a thread: reset, not rebuilt, each draw)
    VertexFetch& fetch = fetchStorage;
    fetch.reset();
    if (!vertexFetch(vs, program.vertexDescriptor, draw, vsBindings, &fetch, why)) {
        return false;
    }

    if (vs.clipMask != 0 || vs.cullMask != 0) {
        return refuse(why, std::string(stageName(vs)) + " writes clip or cull distances: not served");
    }
    if (vs.writesLayer || vs.writesViewport) {
        return refuse(why, std::string(stageName(vs)) + " writes a layer or viewport index: not served");
    }
    // Up to eight colour outputs, with gaps: CoreAnimation's fixed_frag_lph_cph writes [[color(fc_dest_index)]] alone --
    // [[color(1)]] beside an attachment 0 it reads through framebuffer fetch. A slot below the highest that the FS does
    // not write is an RB_MRT entry with nothing to write (no register, no components, no write mask), as turnip leaves
    // an attachment a subpass does not write; each slot it writes goes into an attachment of its own.
    // A stage that writes no colour at all is CoreAnimation's path_edges_fragment, run for the stencil it leaves: it is
    // drawn as one slot nothing is written to, the same entry a gap gets, so attachment 0 keeps what it holds.
    if (fs.numColorOutputs > kMaxColorOutputs) {
        return refuse(why, std::string(stageName(fs)) + " writes " + n(fs.numColorOutputs) + " colour output(s): 8 at most are served");
    }
    // (a stage that writes depth, [[depth(any)]]: its register is the depth the test and the attachment take -- LATE_Z,
    // as the depth is known only after the stage has run -- and with no depth attachment it is written nowhere, as
    // Metal drops it; Resident Evil 4's CopyDepthPS and its shadow passes write it)
    if (fs.stencilRefRegid != kRegidNone || fs.writesStencilref) {
        return refuse(why, std::string(stageName(fs)) + " writes a stencil reference: no stencil attachment is served");
    }
    if (fs.sampleMaskRegid != kRegidNone || fs.writesSmask) {
        return refuse(why, std::string(stageName(fs)) + " writes a sample mask: no multisampling is served");
    }
    if (fs.sampleIdRegid != kRegidNone || fs.sampleMaskInRegid != kRegidNone) {
        return refuse(why, std::string(stageName(fs)) + " reads the sample id or the sample mask: no multisampling is served");
    }
    if (validReg(fs.ijRegid[IJ_PERSP_SAMPLE]) || validReg(fs.ijRegid[IJ_PERSP_CENTROID]) || validReg(fs.ijRegid[IJ_LINEAR_SAMPLE]) ||
        validReg(fs.ijRegid[IJ_LINEAR_CENTROID])) {
        return refuse(why, std::string(stageName(fs)) + " reads centroid or per-sample barycentrics: no multisampling is served");
    }
    if (fs.perSamp) {
        return refuse(why, std::string(stageName(fs)) + " runs per sample: no multisampling is served");
    }
    // (a dual-source stage, [[color(0), index(1)]]: ir3 gives its second colour FRAG_RESULT_DATA1, which is not an
    // attachment but the blend's second source -- one target, two output registers, DUAL_COLOR_IN_ENABLE in the four
    // places tu6_emit_fs_outputs and tu6_emit_blend set it)
    if (fs.readsPrimid) {
        return refuse(why, std::string(stageName(fs)) + " reads the primitive id: not served");
    }
    // private memory: a stage that wants it gets the queue's, laid out at least as large and in the same layout
    for (const auto& [s, b] : {std::pair<const Stage*, const Bindings*>{&vs, &vsBindings}, {&fs, &fsBindings}}) {
        if (s->k.pvtmemSize == 0) continue;
        const PrivateMemory& pm = b->privateMemory;
        if (pm.address == 0) {
            return refuse(why, std::string(stageName(*s)) + " wants " + n(s->k.pvtmemSize) + " bytes of private memory a fiber and none is bound");
        }
        if (pm.perFiber < s->k.pvtmemSize || pm.perWave != s->k.pvtmemPerWave || pm.address % 32 != 0) {
            return refuse(why, std::string(stageName(*s)) + " wants " + n(s->k.pvtmemSize) + " bytes a fiber" + (s->k.pvtmemPerWave ? " laid out a wave" : "") +
                                   ": the private memory bound has " + n(pm.perFiber) + (pm.perWave ? " laid out a wave" : "") + " at " + n(pm.address));
        }
    }
    // --- the target ---
    if (!checkTarget(pass, why)) {
        return false;
    }
    // a pipeline's rasterSampleCount other than the attachments' is drawn at the attachments' count: Metal's API
    // validation names the mismatch, but validation is off in a shipping app, and an Apple GPU then draws -- SiriUICore
    // builds its orb's pipelines at 1 sample and draws them into a 4-sample target. Nothing a stage was compiled into
    // depends on the count (the MSAA state is the attachments', below), so the attachments' is the one taken.
    const uint32_t samples = firstAttachment(pass)->samples();
    const bool dual = fs.dualSrcBlend != 0;
    const uint32_t numRt = dual ? 1u : std::max<uint32_t>(fs.numColorOutputs, 1);   // the attachments drawn into
    const uint32_t numOut = dual ? 2u : numRt;                                      // the registers the stage hands the RB
    for (uint32_t i = 0; i < numRt; i++) {
        const Texture* t = attachmentOf(pass, i).texture;
        if (fs.colorRegid[i] == kRegidNone) continue;   // (a slot nothing is written to: no attachment needed)
        if (t == nullptr) {
            return refuse(why, std::string(stageName(fs)) + " writes [[color(" + n(i) + ")]] and the pass has no colour attachment " + n(i));
        }
        // the FS's colour class against the format's: floats into a unorm/float format, integers into a Uint one (the
        // hardware converts the raw register as the format says, so a mismatch is garbage on the phone, not an error).
        // The class rides in StageOutput::pad of each FRAG_RESULT_DATA0 + i entry, as compiler.cpp's fillStage and the
        // fixture writer put it there (linkProgram reads attachment 0's the same way)
        uint8_t fsClass = kElemFloat;
        for (uint32_t k = 0; k < fs.numOutputs && k < kMaxStageOutputs; k++) {
            if (fs.outputs[k].slot == kFragResultData0 + i) fsClass = fs.outputs[k].pad;
        }
        const FormatInfo& f = t->info();
        uint8_t formatClass = f.element == kElemFloat ? kElemFloat : kElemUint;
        if ((fsClass == kElemFloat) != (formatClass == kElemFloat)) {
            return refuse(why, std::string(stageName(fs)) + " returns " + (fsClass == kElemFloat ? "floats" : "integers") + " into " + f.name +
                                   (i != 0 ? " (colour attachment " + n(i) + ")" : std::string()) + ", which holds " +
                                   (formatClass == kElemFloat ? "floats" : "integers"));
        }
    }
    ClearWords clears[kMaxColorOutputs];
    if (whole && !clearsOf(pass, clears, why)) {
        return false;
    }
    // the blend group: the program's blending (in the program key), the blend colour, the depth and stencil state
    bool gBlend = false;
    if (o.blendZsa && tracked(kGroupBlend)) {
        uint32_t k[4 + 2 + 1 + 2 * 6 + 2] = {};
        uint32_t n = 0;
        for (int i = 0; i < 4; i++) memcpy(&k[n++], &draw.blendColor[i], 4);
        k[n++] = draw.depth.compare;
        k[n++] = draw.depth.write ? 1u : 0u;
        k[n++] = draw.stencil.enabled ? 1u : 0u;
        if (draw.stencil.enabled) {
            for (const StencilFace* f : {&draw.stencil.front, &draw.stencil.back}) {
                k[n++] = f->compare; k[n++] = f->stencilFail; k[n++] = f->depthFail; k[n++] = f->pass; k[n++] = f->readMask; k[n++] = f->writeMask;
            }
            k[n++] = draw.stencil.frontReference;
            k[n++] = draw.stencil.backReference;
        }
        gBlend = grp->need(kGroupBlend, true, k, n * 4);
    }
    const bool doBlend = !tracked(kGroupBlend) || gBlend;
    BlendWords blends[kMaxColorOutputs] = {};
    uint32_t blendMask = 0;
    for (uint32_t i = 0; doBlend && i < numRt; i++) {
        if (fs.colorRegid[i] == kRegidNone) continue;   // RB_MRT_CONTROL 0: no components written, no blend
        const ColorBlend& cb = i == 0 ? program.blend : program.moreBlend[i - 1];
        if (cb.enabled && !dual) {
            // a second source colour asked of a stage that writes none: nothing for the factor to read
            const uint32_t factors[4] = {cb.srcRgb, cb.dstRgb, cb.srcAlpha, cb.dstAlpha};
            static const char* const kWhich[4] = {"source RGB", "destination RGB", "source alpha", "destination alpha"};
            for (int f = 0; f < 4; f++) {
                if (factors[f] >= 15 && factors[f] <= 18) {
                    return refuse(why, std::string("the ") + kWhich[f] + " blend factor " + n(factors[f]) + " reads a second source colour, and " +
                                           stageName(fs) + " writes none ([[color(0), index(1)]])");
                }
            }
        }
        if (!blendWords(cb, attachmentOf(pass, i).texture->info(), &blends[i], why)) {
            return i == 0 ? false : refuse(why, "colour attachment " + n(i) + ": " + *why);
        }
        if (blends[i].enabled) blendMask |= 1u << i;
    }
    clk.mark(phase::kRanges);
    StageTextures vsTex, fsTex;
    if (!stageTextures(vs, vsBindings, pass, &vsTex, why, gmem) || !stageTextures(fs, fsBindings, pass, &fsTex, why, gmem)) {
        return false;
    }
    thread_local std::vector<uint32_t> vsUbos, fsUbos;
    vsUbos.clear();
    fsUbos.clear();
    if (!uboDescriptors(vs, vsBindings, vsProgram, &vsUbos, why) || !uboDescriptors(fs, fsBindings, fsProgram, &fsUbos, why)) {
        return false;
    }
    GfxIbos ibos;
    if (!imageAliases(program, pass, vsBindings, fsBindings, why)) {
        return false;
    }
    if (!gfxIbos(vs, vsBindings, fs, fsBindings, program.fsIboBase, table, &ibos, why)) {
        return false;
    }
    clk.mark(phase::kDesc);
    for (int i = 0; i < 4; i++) {
        if (!std::isfinite(draw.blendColor[i])) {
            return refuse(why, "a blend colour with a non-finite channel (channel " + n(uint32_t(i)) + ")");
        }
    }
    // the depth test is on when it can change anything: a compare other than Always, or a write (turnip's test_enable)
    if (draw.depth.compare > 7) {
        return refuse(why, "depth compare function " + n(draw.depth.compare) + ": MTLCompareFunction runs Never 0 to Always 7");
    }
    const bool depthTest = draw.depth.compare != 7 || draw.depth.write;
    const StencilState& st = draw.stencil;
    if (st.enabled && pass.stencil == nullptr) {
        return refuse(why, "a stencil test with no stencil attachment");
    }
    for (const StencilFace* f : {&st.front, &st.back}) {
        if (st.enabled && (f->compare > 7 || f->stencilFail > 7 || f->depthFail > 7 || f->pass > 7)) {
            return refuse(why, "a stencil face of compare " + n(f->compare) + " and operations " + n(f->stencilFail) + " / " + n(f->depthFail) + " / " + n(f->pass) +
                                   ": MTLCompareFunction and MTLStencilOperation run 0 to 7");
        }
    }
    if (depthTest && pass.depth == nullptr) {
        return refuse(why, "a depth test (compare " + n(draw.depth.compare) + (draw.depth.write ? ", write" : "") + ") with no depth attachment");
    }
    // --- the draw ---
    pc_di_primtype prim = DI_PT_TRILIST;
    switch (draw.primitive) {
    case Primitive::kTriangle: prim = DI_PT_TRILIST; break;
    case Primitive::kTriangleStrip: prim = DI_PT_TRISTRIP; break;
    // lines are one pixel wide in Metal: GRAS_SU_CNTL's LINEHALFWIDTH is already 2 quarters (a6xx.hpp: grasSuCntl) and
    // its LINE_MODE RECTANGULAR, turnip's for Vulkan's default lines (tu6_emit_rast)
    case Primitive::kLine: prim = DI_PT_LINELIST; break;
    case Primitive::kLineStrip: prim = DI_PT_LINESTRIP; break;
    // a point is as large as the VS's [[point_size]] (linked after the position, PC_VS_OUT_CNTL.PSIZE), else the
    // GRAS_SU_POINT_SIZE of 1 the rasterizer state writes; Metal leaves a point with no size undefined
    case Primitive::kPoint: prim = DI_PT_POINTLIST; break;
    default:
        return refuse(why, "primitive " + n(uint32_t(draw.primitive)) + ": MTLPrimitiveType is Point (0), Line (1), LineStrip (2), Triangle (3) or TriangleStrip (4)");
    }
    const bool indirect = draw.indirect != nullptr;
    if (indirect) {
        const uint64_t words = draw.indexBuffer != nullptr ? 5 : 4;
        if (draw.indirectOffset % 4 != 0 || draw.indirectOffset > draw.indirect->length() ||
            4 * words > draw.indirect->length() - draw.indirectOffset) {
            return refuse(why, "an indirect draw's arguments at " + n(draw.indirectOffset) + " of a " + n(draw.indirect->length()) + "-byte buffer: " + n(words) +
                                   " words inside it, at a multiple of 4");
        }
        // CP_DRAW_INDIRECT_MULTI writes the draw's own params (draw id, vertex offset, first instance) at DST_OFF, and a
        // DST_OFF of 0 is its "none" (tu_cmd_buffer.cc:6119): a VS reading them from vec4 0 cannot be given them
        if (vs.k.driverParamsOffsetVec4 == 0) {
            return refuse(why, std::string(stageName(vs)) + " reads its base vertex and instance from c0, which an indirect draw cannot write (DST_OFF 0 is none)");
        }
    } else if (draw.vertexCount == 0) {
        return refuse(why, "a draw of 0 vertices");
    } else if (draw.instanceCount == 0) {
        return refuse(why, "a draw of 0 instances");
    }
    if (draw.visibilityMode > 2) {
        return refuse(why, "visibility result mode " + n(draw.visibilityMode) + ": MTLVisibilityResultMode is Disabled (0), Boolean (1) or Counting (2)");
    }
    if (draw.visibilityMode != 0) {
        if (draw.visibility == nullptr) {
            return refuse(why, "a visibility result mode and no visibility result buffer in the pass");
        }
        if (draw.visibilityOffset % 8 != 0 || draw.visibilityOffset > draw.visibility->length() ||
            8 > draw.visibility->length() - draw.visibilityOffset) {
            return refuse(why, "a visibility result at offset " + n(draw.visibilityOffset) + ": a multiple of 8 with its 8 bytes inside the " +
                                   n(draw.visibility->length()) + "-byte buffer");
        }
    }
    uint32_t indexSize = 0;
    uint64_t maxIndices = 0;
    if (draw.indexBuffer != nullptr) {
        if (draw.indexType > 1) {
            return refuse(why, "index type " + n(draw.indexType) + ": MTLIndexType is UInt16 (0) or UInt32 (1)");
        }
        indexSize = draw.indexType == 0 ? 2 : 4;
        if (draw.indexOffset % indexSize != 0 || draw.indexOffset > draw.indexBuffer->length()) {
            return refuse(why, "an index buffer offset of " + n(draw.indexOffset) + ": a multiple of the index size (" + n(indexSize) + ") inside the buffer");
        }
        maxIndices = (draw.indexBuffer->length() - draw.indexOffset) / indexSize;
        if (!indirect && draw.vertexCount > maxIndices) {
            return refuse(why, "a draw of " + n(draw.vertexCount) + " indices from an index buffer holding " + n(maxIndices) + " past its offset");
        }
        if (draw.baseVertex < 0) {
            return refuse(why, "a base vertex of " + std::to_string(draw.baseVertex) + ": a negative one is not served (VFD_INDEX_OFFSET is added unsigned)");
        }
        if (maxIndices > 0xffffffffull) maxIndices = 0xffffffffull;
    }
    if (draw.cullMode > 2 || draw.winding > 1) {
        return refuse(why, "cull mode " + n(draw.cullMode) + ", winding " + n(draw.winding) + ": MTLCullMode is 0 to 2, MTLWinding 0 or 1");
    }
    const auto [W, H] = windowOf(pass);
    const Viewport& vp = draw.viewport;
    if (!finite(vp.x) || !finite(vp.y) || !finite(vp.width) || !finite(vp.height) || !finite(vp.znear) || !finite(vp.zfar)) {
        return refuse(why, "a viewport with a non-finite value");
    }
    if (!(vp.width > 0.0) || !(vp.height > 0.0)) {
        return refuse(why, "a viewport of " + n(uint64_t(std::max(vp.width, 0.0))) + " x " + n(uint64_t(std::max(vp.height, 0.0))) + " pixels: both sides must be positive");
    }
    // A viewport may reach past the target, as Metal's may (sokol's sgl sample draws through a 406 x 406 one into a 375 x
    // 812 drawable): what falls outside is clipped by the viewport scissor, which step 16 clamps to the window. One that
    // covers no pixel of the window at all would need an empty scissor, which inclusive corners cannot say: refused.
    if (vp.x >= double(W) || vp.y >= double(H) || vp.x + vp.width <= 0.0 || vp.y + vp.height <= 0.0) {
        return refuse(why, "viewport (" + std::to_string(vp.x) + ", " + std::to_string(vp.y) + ", " + std::to_string(vp.width) + ", " + std::to_string(vp.height) +
                               ") covers no pixel of the " + n(W) + " x " + n(H) + " target");
    }
    Scissor sc = draw.scissor;
    if (sc.width == 0) {
        sc = Scissor{0, 0, W, H};   // render.hpp: width 0 is the whole target
    } else if (sc.height == 0) {
        return refuse(why, "a scissor of " + n(sc.width) + " x 0 pixels: an empty scissor draws nothing (width 0 means the whole target)");
    } else if (uint64_t(sc.x) + sc.width > W || uint64_t(sc.y) + sc.height > H) {
        return refuse(why, "scissor (" + n(sc.x) + ", " + n(sc.y) + ", " + n(sc.width) + ", " + n(sc.height) + ") lies outside the " + n(W) + " x " + n(H) + " target");
    }
    // --- the link: ir3_link_shaders over the two stages' tables (src/link.cpp), recomputed here so that a hand-built
    // Program needs none and the one linkProgram stored cannot disagree with the registers
    Linkage link{};
    if (gLink) {
        if (!render::link(vs, fs, &link, why)) {
            return false;
        }
        if (link.cnt == 0 || link.cnt > kMaxStageOutputs || link.positionLoc == kLocNone || link.maxLoc == 0) {
            return refuse(why, "the link of " + std::string(stageName(vs)) + " and " + stageName(fs) + " has no position entry");
        }
    }

    // --- nothing is refused from here on: the table, then the stream ---
    clk.mark(phase::kCheck);
    if (whole) {
        tableStart(tableCpu);
    }
    memset(tableCpu + kTableFbReadFlushAt, 0, 4);   // (the draw's own table: zero before the flush below writes it)
    memcpy(tableCpu + kGfxIboAt, ibos.words, size_t(ibos.count) * 64);
    // (the descriptors the stages load, numTex and numSamp of them, and not the 16 slots' worth of zeros around them:
    // the loads and the prefetches read no more, and each draw's table is 5 KB of write-combined memory a draw)
    memcpy(tableCpu + kFsTexConstAt, fsTex.texWords, size_t(fsTex.numTex) * sizeof fsTex.texWords[0]);
    memcpy(tableCpu + kFsTexSampAt, fsTex.sampWords, size_t(fsTex.numSamp) * sizeof fsTex.sampWords[0]);
    memcpy(tableCpu + kVsTexConstAt, vsTex.texWords, size_t(vsTex.numTex) * sizeof vsTex.texWords[0]);
    memcpy(tableCpu + kVsTexSampAt, vsTex.sampWords, size_t(vsTex.numSamp) * sizeof vsTex.sampWords[0]);
    clk.mark(phase::kTable);
    MrtWords mrts[kMaxColorOutputs] = {};
    uint32_t srgbMask = 0;
    for (uint32_t i = 0; gPass && i < numRt; i++) {
        // (an unwritten slot with no attachment of its own names another attachment's memory: valid, and never written.
        // In a pass of depth alone it names the depth texture's, as RGBA8 -- 4 bytes a pixel as Depth32Float's plane is,
        // so its rows are the depth's rows; R16Unorm for Depth16Unorm's 2 -- which RB_MRT_CONTROL 0 never lets it write;
        // memory the pass owns rather than address 0, which nothing maps)
        // (a dead one -- Options::deadMrt, its bin none -- as a slot with no attachment: its own format's rows from GMEM base 0 ran past
        // the bins into the CCU's colour cache, origin/common 957b6417)
        const Attachment a = ((o.deadMrt >> i) & 1) ? Attachment{} : attachmentOf(pass, i);
        const Texture* named = a.texture != nullptr ? a.texture : firstAttachment(pass) != pass.depth ? firstAttachment(pass) : nullptr;
        if (named == nullptr) {
            const Texture& d = *pass.depth;
            const FormatInfo& rgba = *formatInfo(d.info().bytesPerPixel == 2 ? PixelFormat::kR16Unorm : PixelFormat::kRGBA8Unorm);
            mrts[i] = MrtWords{rbMrtBufInfo(rgba.fmt6, TILE6_LINEAR, rgba.swap), rbMrtPitch(uint32_t(d.bytesPerRow())), rbMrtArrayPitch(uint32_t(d.buffer()->length())),
                               uint32_t(d.gpuAddress()), uint32_t(d.gpuAddress() >> 32), 0, spFsMrtReg(rgba.fmt6, false, false), false};
            continue;
        }
        mrts[i] = a.texture != nullptr ? mrtWords(*named, a.level, a.slice)
                                       : mrtWords(*named, named == attachmentOf(pass, 0).texture ? attachmentOf(pass, 0).level : 0,
                                                  named == attachmentOf(pass, 0).texture ? attachmentOf(pass, 0).slice : 0);
        if (mrts[i].srgb && fs.colorRegid[i] != kRegidNone) srgbMask |= 1u << i;
    }
    // each attachment's bin in a pass drawn in tiles
    for (uint32_t i = 0; gPass && gmem != nullptr && i < numRt; i++) {
        if (attachmentOf(pass, i).texture != nullptr && ((o.deadMrt >> i) & 1) == 0) mrts[i].baseGmem = gmem->base[i];
    }
    const a6xx_threadsize fsThreads = fs.k.doubleThreadsize ? THREAD128 : THREAD64;
    const uint32_t* ij = fs.ijRegid;

    pm4::Stream& sp = sinkOf(kGroupPass);
    pm4::Stream& sl = sinkOf(kGroupLink);
    if (whole) {
        passStart(stream, W, H, table, o);
        // a Clear: the 2D engine fills the target before any draw state is written, as turnip's subpass begin does it;
        // the depth attachment's Clear after it (tu_clear_sysmem_attachment, each attachment in turn)
        clearAll(stream, pass, clears, table);
        zsClears(stream, pass, table);
    }
    // A framebuffer fetch reads the target through the texture unit while the RB writes it through the colour CCU: what
    // the draws before this one (or the pass's Clear) wrote is put in memory and the texture caches dropped before it
    // runs -- turnip's barrier for a sysmem feedback loop (FD_CCU_CLEAN_COLOR | FD_CACHE_INVALIDATE), the CCU flush
    // waited for as the tail waits for its own. Within ONE draw nothing orders a pixel's read after an earlier
    // primitive's write of it: Metal's raster order is not kept between overlapping primitives of one draw.
    // In a tile the draws before it wrote GMEM, not memory, so there is nothing to flush; but the texture unit keeps
    // what it read of the bin before (a second fetch in a pass read the tile as it was loaded, probe 9u: 4096 of 4096),
    // so they are waited for and its caches dropped.
    // In raster order the rasterizer orders a fetch after what the fetching draws before it wrote, but knows nothing of
    // the draws before those (fd6_draw.cc: CoreAnimation's label shadow over icons, the first triangle of each quad read
    // another tile): the first fetching draw after one that did not still gets the barrier. SpringBoard with the
    // ordering alone showed a widget's text cut by a band and the App Library's blur in blocks.
    // (in GMEM only: in sysmem the ordering bought nothing measurable over the barrier -- SpringBoard's heaviest passes
    // took some 50 ms either way -- and the barrier is what SpringBoard was looked at with)
    // In sysmem the barrier stays and the rasterizer's ordering comes on top of it, for what the barrier cannot order:
    // one draw's own primitives over each other. RenderBox accumulates a path's coverage by programmable blending --
    // its uber_fragment reads [[color(1)]], a float2, adds its own and writes it back -- with every edge of the path in
    // ONE draw, overlapping; unordered, a fragment read the coverage before the primitive under it had written it, and
    // iconservicesagent's icons came out with rows missing and their right edges cut straight (the contributions of the
    // right-hand edges lost). FLUSH_PER_OVERLAP_AND_OVERWRITE is turnip's mode for a sysmem feedback loop
    // (tu6_emit_prim_mode_sysmem, tu_pipeline.cc:3351-3380): flushed where primitives overlap, nothing where they do not.
    const bool ordered = (fs.fbRead || o.fbReadOrderAll) && o.fbReadOrdered && gmem != nullptr;
    const bool orderedSysmem = fs.fbRead && o.fbReadOrderedSysmem && gmem == nullptr;
    const bool barrier = fs.fbRead && o.fbReadBarrier && (!ordered || !afterFetch);
    // (the CACHE_INVALIDATE event goes down the pipeline behind the draws before it, as turnip's barrier has it -- its
    // events, then the one wait: the home screen's main pass, 117 draws in 56 tiles, 18.19 ms with a wait before it as
    // well, 17.57 without, its paths the same to the pixel, metal_gmem_cycle=0,1024@20, logs/085911-run.log)
    // (fbReadBarrierNoWait: the event alone, as fd6_draw.cc's barrier for CoreAnimation's label shadows over icons on a642l -- "a UCHE invalidate alone" mended it; metal_gmem_off 131072)
    if (barrier && gmem != nullptr) {
        if (!o.fbReadBarrierLight && !o.fbReadBarrierNoWait) stream.waitForIdle();
        event(stream, CACHE_INVALIDATE);
        if (!o.fbReadBarrierNoWait) stream.waitForIdle();
    }
    if (barrier && gmem == nullptr && o.fbReadBarrierLean) {
        // turnip (tu6_emit_flushes): the events go down the pipeline behind the draws before them, the one WFI after is the wait for all
        eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableFbReadFlushAt, kFbReadFlushValue, false);
        event(stream, CACHE_INVALIDATE);
        stream.waitForIdle();
    } else if (barrier && gmem == nullptr) {
        stream.waitForIdle();
        eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableFbReadFlushAt, kFbReadFlushValue, false);
        waitForWord(stream, table + kTableFbReadFlushAt, kFbReadFlushValue);
        event(stream, CACHE_INVALIDATE);
        stream.waitForIdle();
    }
    // 4. no depth attachment (tu6_emit_zs :415-433; fd6 emit_zs(NULL), fd6_gmem.cc:231-247): RB_DEPTH_BUFFER_INFO
    // DEPTH6_NONE with its pitches and bases 0, GRAS_SU_DEPTH_BUFFER_INFO 0, RB_STENCIL_INFO 0
    // With one (tu6_emit_zs :437-475; fd6 emit_zs, fd6_gmem.cc:180-229): DEPTH6_32, the texture's pitch and layer size,
    // its base, BASE_GMEM 0 in sysmem, the same format in GRAS_SU_DEPTH_BUFFER_INFO, the flag buffer 0 (no UBWC), no
    // stencil. A6XX's RB_DEPTH_BUFFER_INFO has no tile field: the RB reads and writes depth TILE6_3, the only layout the
    // hardware has for it (fd6_layout.c:157-164), which is how texture.cpp lays a Depth32Float texture out.
    if (gPass && o.zsNone && pass.depth == nullptr) {
        regs(sp, REG_A6XX_RB_DEPTH_BUFFER_INFO, {A6XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT(DEPTH6_NONE), 0, 0, 0, 0, 0});
        reg(sp, REG_A6XX_GRAS_SU_DEPTH_BUFFER_INFO, A6XX_GRAS_SU_DEPTH_BUFFER_INFO_DEPTH_FORMAT(DEPTH6_NONE));
        reg(sp, REG_A6XX_RB_STENCIL_INFO, 0);
    }
    if (gPass && pass.depth != nullptr) {
        const Texture& d = *pass.depth;
        // (a depth array's layer: that many tiled planes on, sliceBytes apart)
        // (tu6_emit_zs: Z16_UNORM is DEPTH6_16, Z32_FLOAT and its stencil twin DEPTH6_32; fd6_pipe2depth)
        const a6xx_depth_format depthFmt = d.info().format == PixelFormat::kDepth16Unorm ? DEPTH6_16 : DEPTH6_32;
        const uint64_t depthAt = d.levelAddress(pass.depthLevel) + uint64_t(pass.depthSlice) * d.sliceBytes();
        regs(sp, REG_A6XX_RB_DEPTH_BUFFER_INFO,
             {A6XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT(depthFmt), A6XX_RB_DEPTH_BUFFER_PITCH(uint32_t(d.level(pass.depthLevel).pitch)),
              A6XX_RB_DEPTH_BUFFER_ARRAY_PITCH(uint32_t(d.depthPlaneBytes())), uint32_t(depthAt), uint32_t(depthAt >> 32), 0});
        reg(stream, REG_A6XX_GRAS_SU_DEPTH_BUFFER_INFO, A6XX_GRAS_SU_DEPTH_BUFFER_INFO_DEPTH_FORMAT(depthFmt));
        regs(stream, REG_A6XX_RB_DEPTH_FLAG_BUFFER_BASE, {0, 0, 0});
        if (pass.stencil != nullptr) {
            // the S8 plane as a separate stencil buffer (tu6_emit_zs's D32_SFLOAT_S8_UINT branch): SEPARATE_STENCIL, its
            // pitch and layer, its base, BASE_GMEM 0; A6XX's RB_STENCIL_INFO has no tile field -- stencil is TILE6_3, as laid out
            const uint64_t sb = d.gpuAddress() + d.stencilOffset();
            regs(stream, REG_A6XX_RB_STENCIL_INFO, {A6XX_RB_STENCIL_INFO_SEPARATE_STENCIL, uint32_t(d.stencilPitch() >> 6), uint32_t(d.stencilPlaneBytes() >> 6),
                                                    uint32_t(sb), uint32_t(sb >> 32), 0});
        } else {
            reg(stream, REG_A6XX_RB_STENCIL_INFO, 0);
        }
    }
    // 5. the colour target (tu6_emit_mrt, tu_cmd_buffer.cc:482-576; r3d_dst, tu_clear_blit.cc:1380-1408; fd6 emit_mrt,
    // fd6_gmem.cc:60-147): RB_MRT[0]'s six registers as one pkt4 (BUF_INFO, PITCH, ARRAY_PITCH, BASE lo/hi, BASE_GMEM;
    // a seventh would land in RB_MRT_CONTROL[1]), SP_FS_MRT_REG[0], the flag buffer's three words 0 (no UBWC; inert
    // while RB_RENDER_CNTL.FLAG_MRTS is clear), GRAS_LRZ_MRT_BUF_INFO_0 the format, dither off, the sRGB bit in both
    // copies, GRAS_MAX_LAYER_INDEX 0
    // ...and RB_MRT[i] / SP_FS_MRT_REG[i] / the flag buffer for each further target the FS writes, the sRGB bit of each
    // in both copies (SRGB_MRTn is bit n in both registers)
    if (gPass && o.mrt) {
        for (uint32_t i = 0; i < numRt; i++) {
            const MrtWords& m = mrts[i];
            regs(sp, regRbMrt(REG_A6XX_RB_MRT_BUF_INFO, i), {m.bufInfo, m.pitch, m.arrayPitch, m.baseLo, m.baseHi, m.baseGmem});
            reg(sp, regSpFsMrtReg(i), m.spFsMrtReg);
            regs(sp, regRbMrtFlagBuffer(REG_A6XX_RB_MRT_FLAG_BUFFER_ADDR, i), {m.flagLo, m.flagHi, m.flagPitch});
        }
        reg(sp, REG_A6XX_GRAS_LRZ_MRT_BUF_INFO_0, A6XX_GRAS_LRZ_MRT_BUF_INFO_0_COLOR_FORMAT(mrtFormatOf(mrts[0].bufInfo)));
        reg(sp, REG_A6XX_RB_DITHER_CNTL, 0);
        reg(sp, REG_A6XX_RB_SRGB_CNTL, srgbMask);
        reg(sp, REG_A6XX_SP_SRGB_CNTL, srgbMask);
        reg(sp, REG_A6XX_GRAS_MAX_LAYER_INDEX, 0);
    }
    // 6. one sample (tu6_emit_msaa, tu_cmd_buffer.cc:892-910; fd6 emit_msaa, fd6_gmem.cc:1037-1061): RAS_MSAA_CNTL 0 and
    // DEST_MSAA_CNTL MSAA_DISABLE in the three blocks, the sample-location configs 0 (fd6_context.cc:300-306),
    // RB_BLIT_GMEM_MSAA_CNTL 0 (fd6's)
    // ...or a multisample pass's count in all three blocks without MSAA_DISABLE, as tu6_emit_msaa writes it: the GRAS
    // covers samples, the RB writes each covered one, the FS still runs once a pixel (no sample shading). The sample
    // configs stay 0, the standard locations (tu6_emit_sample_locations without custom ones).
    if (gPass && o.msaaOff) {
        const a3xx_msaa_samples m = samples == 4 ? MSAA_FOUR : samples == 2 ? MSAA_TWO : MSAA_ONE;
        regs(sp, REG_A6XX_SP_TP_RAS_MSAA_CNTL, {A6XX_SP_TP_RAS_MSAA_CNTL_SAMPLES(m),
                                                    m == MSAA_ONE ? A6XX_SP_TP_DEST_MSAA_CNTL_MSAA_DISABLE : A6XX_SP_TP_DEST_MSAA_CNTL_SAMPLES(m)});
        reg(sp, REG_A6XX_SP_TP_SAMPLE_CONFIG, 0);
        regs(sp, REG_A6XX_GRAS_RAS_MSAA_CNTL, {A6XX_GRAS_RAS_MSAA_CNTL_SAMPLES(m),
                                                   m == MSAA_ONE ? A6XX_GRAS_DEST_MSAA_CNTL_MSAA_DISABLE : A6XX_GRAS_DEST_MSAA_CNTL_SAMPLES(m), 0});   // ..., GRAS_SAMPLE_CONFIG
        regs(sp, REG_A6XX_RB_RAS_MSAA_CNTL, {A6XX_RB_RAS_MSAA_CNTL_SAMPLES(m),
                                                 m == MSAA_ONE ? A6XX_RB_DEST_MSAA_CNTL_MSAA_DISABLE : A6XX_RB_DEST_MSAA_CNTL_SAMPLES(m), 0});       // ..., RB_SAMPLE_CONFIG
        // (a multisample pass in tiles: the bins hold SAMPLES samples a pixel, which the RB's blits read under this count too --
        // tu6_emit_msaa's RB_MSAA_CNTL; sysmem and one sample keep the 0 they had)
        reg(sp, REG_A6XX_RB_BLIT_GMEM_MSAA_CNTL, gmem != nullptr ? A6XX_RB_BLIT_GMEM_MSAA_CNTL_SAMPLES(m) : 0u);
    }
    // 7. RB_RENDER_CNTL: CCUSINGLECACHELINESIZE 2 in both pipelines (tu_cmd_buffer.cc:633-693; fd6_gmem.cc:531-552), 0 in
    // r3d_dst (tu_clear_blit.cc:1408) -- renderCntlZero for the bisect. A plain type-4: has_cp_reg_write is false here.
    if (gPass && o.renderCntl) {
        uint32_t flagMrts = 0;
        for (uint32_t i = 0; i < numRt; i++) flagMrts |= mrts[i].flagPitch != 0 ? 1u << i : 0u;
        reg(sp, REG_A6XX_RB_RENDER_CNTL, o.renderCntlZero ? 0u : rbRenderCntlSysmem() | A6XX_RB_RENDER_CNTL_FLAG_MRTS(flagMrts));
    }
    // 8. LRZ off (tu_lrz.cc:936-944 via a zero state; r3d :1622-1623; fd6 build_lrz with no zsbuf, fd6_emit.cc:262-270)
    // and fd6's zeroed LRZ buffer registers (emit_lrz, fd6_gmem.cc:250-260): BASE (2), PITCH, FAST_CLEAR_BUFFER_BASE (2)
    if (gPass && o.lrzOff) {
        reg(sp, REG_A6XX_GRAS_LRZ_CNTL, 0);
        reg(sp, REG_A6XX_RB_LRZ_CNTL, 0);
        regs(sp, REG_A6XX_GRAS_LRZ_BUFFER_BASE, {0, 0, 0, 0, 0});
    }
    // 9. program config (tu6_emit_program_config, tu_pipeline.cc:1272-1300; fd6 setup_config_stateobj, fd6_program.cc:
    // 400-458): HLSQ_INVALIDATE_CMD for the five graphics stages and the 3D IBOs, then SP_xS_CONFIG / HLSQ_xS_CNTL per
    // stage with HS, DS and GS off (NTEX = NSAMP = num_samp = 0; CONSTLEN in the field's units of 4 vec4, the FS's 0 is
    // ENABLED alone), SP_IBO_COUNT 0 (fd6's nibo(fs))
    done(kGroupPass);
    // the program groups: the stages' config and control registers (the program key), and each stage's object start and private
    // memory (the program key, the program's address, the private memory the stage is given)
    const bool gConfig = ask(kGroupConfig, true, nullptr, 0);
    pm4::Stream& pc = sinkOf(kGroupConfig);
    auto stageKey = [&](const Stage& st, const Bindings& b, uint64_t address, uint32_t* k) {
        const PrivateMemory pm = st.k.pvtmemSize != 0 ? b.privateMemory : PrivateMemory{};
        k[0] = uint32_t(address); k[1] = uint32_t(address >> 32);
        k[2] = uint32_t(pm.address); k[3] = uint32_t(pm.address >> 32); k[4] = pm.perFiber; k[5] = pm.perSp; k[6] = pm.perWave ? 1u : 0u;
    };
    uint32_t kvs[7] = {}, kfs[7] = {};
    stageKey(vs, vsBindings, vsProgram, kvs);
    stageKey(fs, fsBindings, fsProgram, kfs);
    const bool gProgVs = ask(kGroupProgVs, true, kvs, sizeof kvs);
    const bool gProgFs = ask(kGroupProgFs, true, kfs, sizeof kfs);
    // (metal_prog_sticky, render.hpp sw::progSticky: the stages hold what the last draw of this stream loaded, the same program. Read
    // before done() marks a group the same. Not where tiles may skip draws by visibility, nor under the binning bisect's stages 3 and up,
    // whose CP may skip a body IB2 in a tile: a skipped draw's loads would be missing)
    const bool sticky = sw::progSticky && !o.visCullUse && !(o.gmemBinning && o.gmemBinningStage >= 3) && tracked(kGroupConfig) && tracked(kGroupProgVs) && tracked(kGroupProgFs) &&
                        grp->sameAsLast(kGroupConfig) && grp->sameAsLast(kGroupProgVs) && grp->sameAsLast(kGroupProgFs);
    if (o.programConfig) {
        if (!sticky) reg(stream, REG_A6XX_HLSQ_INVALIDATE_CMD,
            A6XX_HLSQ_INVALIDATE_CMD_VS_STATE | A6XX_HLSQ_INVALIDATE_CMD_HS_STATE | A6XX_HLSQ_INVALIDATE_CMD_DS_STATE |
                A6XX_HLSQ_INVALIDATE_CMD_GS_STATE | A6XX_HLSQ_INVALIDATE_CMD_FS_STATE | A6XX_HLSQ_INVALIDATE_CMD_GFX_IBO);
        if (gConfig) reg(pc, REG_A6XX_SP_VS_CONFIG, spXsConfig(vs.k.numSamp, vs.k.numSamp, vs.k.numIbos));
        if (gConfig) reg(pc, REG_A6XX_HLSQ_VS_CNTL, hlsqVsCntl(vs.k.constlen));
        if (gConfig) reg(pc, REG_A6XX_SP_HS_CONFIG, 0);
        if (gConfig) reg(pc, REG_A6XX_HLSQ_HS_CNTL, 0);
        if (gConfig) reg(pc, REG_A6XX_SP_DS_CONFIG, 0);
        if (gConfig) reg(pc, REG_A6XX_HLSQ_DS_CNTL, 0);
        if (gConfig) reg(pc, REG_A6XX_SP_GS_CONFIG, 0);
        if (gConfig) reg(pc, REG_A6XX_HLSQ_GS_CNTL, 0);
        if (gConfig) reg(pc, REG_A6XX_SP_FS_CONFIG, spXsConfig(fs.k.numSamp, fs.k.numSamp, fs.k.numIbos));
        if (gConfig) reg(pc, REG_A6XX_HLSQ_FS_CNTL, hlsqFsCntl(fs.k.constlen));
        done(kGroupConfig);
        // the 3D IBO table's count (fd6's nibo(fs); here the larger of the two stages', the table being one), and the table
        // itself: CP_LOAD_STATE6 (the plain opcode) of ST6_SHADER into SB6_IBO, as both witnesses load it (tu_pipeline.cc:
        // 183, fd6_image.cc:308-335 -- bindless there, from the table here, the SP_CS_IBO way), then SP_IBO at it
        reg(stream, REG_A6XX_SP_IBO_COUNT, ibos.count);
        if (ibos.count != 0) {
            uint32_t w[3] = {loadState6_0(0, ST6_SHADER, SS6_INDIRECT, SB6_IBO, ibos.count), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(table + kGfxIboAt)),
                             CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t((table + kGfxIboAt) >> 32))};
            stream.packet(CP_LOAD_STATE6, w, 3);
            reg64(stream, REG_A6XX_SP_IBO, table + kGfxIboAt);
        }
    }
    // 10. the two programs (tu6_emit_xs, tu_shader.cc:1238-1356; fd6_emit_shader, fd6_program.cc:100-245): CTRL_REG0 (the
    // VS's MERGEDREGS is bit 20 and it has no THREADSIZE; the FS's has THREADSIZE, VARYING, UNK24 always, MERGEDREGS bit
    // 31), INSTRLEN, the 7-register OBJ_START block with the private memory's address and layout (zeros for a stage with
    // none), HW_STACK_OFFSET the per-SP size as turnip writes it (tu_shader.cc:1328-1338), the ST6_SHADER
    // preload of min(instrlen, 127) units from the 128-byte aligned program, the immediates as compute uploads them
    // (ST6_CONSTANTS, direct, at immediatesOffsetVec4)
    // ... then the pushed constant ranges, indirect, as compute uploads them (fd6_emit_user_consts / tu6_emit_xs's ranges,
    // tu_shader.cc:1397-1421) into the stage's own block
    auto programOf = [&](bool genc, Group group, const Stage& s, const Bindings& b, const PushedRanges& ranges, const std::vector<uint32_t>& ubos, uint64_t address,
                         uint32_t ctrlReg0, uint32_t regCtrl0, uint32_t regInstrlen, uint32_t regObjFirstExec, uint32_t regHwStackOffset) {
        pm4::Stream& rs = sinkOf(group);
        if (genc) reg(rs, regCtrl0, ctrlReg0);
        if (genc) reg(rs, regInstrlen, s.k.instrlen);
        // (the CS's field helpers: the VS's and the FS's registers lay their fields out the same, and tu6_emit_xs writes
        // every stage's through the VS's)
        const PrivateMemory pm = s.k.pvtmemSize != 0 ? b.privateMemory : PrivateMemory{};
        if (genc) regs(rs, regObjFirstExec,
             {0, uint32_t(address), uint32_t(address >> 32), A6XX_SP_CS_PVT_MEM_PARAM_MEMSIZEPERITEM(pm.perFiber), uint32_t(pm.address),
              uint32_t(pm.address >> 32), A6XX_SP_CS_PVT_MEM_SIZE_TOTALPVTMEMSIZE(pm.perSp) | (pm.perWave ? A6XX_SP_CS_PVT_MEM_SIZE_PERWAVEMEMLAYOUT : 0u)});
        if (genc) reg(rs, regHwStackOffset, A6XX_SP_CS_PVT_MEM_HW_STACK_OFFSET_OFFSET(pm.perSp));
        if (phase::on && tracked(group) && grp->sameAsLast(group)) phase::sameProgStages++;
        done(group);
        size_t loadFrom = stream.words().size();
        if (!sticky) loadIndirect(stream, s, ST6_SHADER, 0, std::min(s.k.instrlen, kInstrCacheSize), address);
        if (s.k.numImmediates != 0 && !sticky) {
            const uint32_t padded = (s.k.numImmediates + 3) & ~3u;   // (whole vec4: the tail zeros)
            loadDirect(stream, s, ST6_CONSTANTS, s.k.immediatesOffsetVec4, padded / 4, s.k.immediates, s.k.numImmediates, padded);
        }
        if (phase::on) phase::loadWords += stream.words().size() - loadFrom;
        for (const PushedRange& r : ranges) {
            if (r.copy) {
                if (phase::on) phase::copiedRanges++;
                // (the copy landed before the load reads it: CP_WAIT_MEM_WRITES, then the micro engine caught up, as
                // turnip waits after its own CP_MEM_TO_MEM)
                stream.memcpy(table + r.copyAt, r.from, r.units * 4);
                stream.packet(pm4::kWaitMemWrites, nullptr, 0);
                stream.waitForMe();
                loadIndirect(stream, s, ST6_CONSTANTS, r.offsetVec4, r.units, table + r.copyAt);
            } else if (!r.words.empty()) {
                loadDirect(stream, s, ST6_CONSTANTS, r.offsetVec4, r.units, r.words.data(), uint32_t(r.words.size()));
            } else {
                loadIndirect(stream, s, ST6_CONSTANTS, r.offsetVec4, r.units, r.from);
            }
        }
        // the UBO descriptors from the packet, before the constants in Gallium's order (fd6_emit_user_consts :332-337;
        // the two loads do not overlap, so the order is the witness's and nothing more)
        std::vector<uint32_t>* lastUbos = tracked(group) ? &grp->lastUbos[group == kGroupProgVs ? 0 : 1] : nullptr;
        if (!ubos.empty() && !(sticky && lastUbos != nullptr && *lastUbos == ubos)) {
            loadFrom = stream.words().size();
            loadDirect(stream, s, ST6_UBO, 0, uint32_t(ubos.size() / 2), ubos.data(), uint32_t(ubos.size()));
            if (phase::on) phase::loadWords += stream.words().size() - loadFrom;
        }
        if (lastUbos != nullptr) *lastUbos = ubos;
    };
    if (o.programVs) {
        programOf(gProgVs, kGroupProgVs, vs, vsBindings, vsRanges, vsUbos, vsProgram, spVsCtrlReg0(uint32_t(vs.k.maxReg + 1), uint32_t(vs.k.maxHalfReg + 1), vs.k.branchstackHw, vs.k.mergedRegs, vs.k.earlyPreamble),
                  REG_A6XX_SP_VS_CTRL_REG0, REG_A6XX_SP_VS_INSTRLEN, REG_A6XX_SP_VS_OBJ_FIRST_EXEC_OFFSET, REG_A6XX_SP_VS_PVT_MEM_HW_STACK_OFFSET);
    }
    // 10a. the VS's driver params, every draw since they are the draw's own (tu6_emit_vs_params, tu_cmd_buffer.cc:
    // 6135-6205: one vec4 of draw id, vertex offset, first instance, 0). The AIR front end reads Metal's [[base_vertex]]
    // as first_vertex and makes [[instance_id]] the hardware's zero-based id plus base_instance, so a VS with either
    // reads these; the vertex offset is the one VFD_INDEX_OFFSET adds, the base vertex of an indexed draw or the
    // vertex start of the other kind, as Vulkan's firstVertex is.
    if (vs.k.driverParamsOffsetVec4 >= 0) {
        const uint32_t params[4] = {0, draw.indexBuffer != nullptr ? uint32_t(draw.baseVertex) : draw.vertexStart, draw.baseInstance, 0};
        loadDirect(stream, vs, ST6_CONSTANTS, uint32_t(vs.k.driverParamsOffsetVec4), 1, params, 4);
    }
    if (o.programFs) {
        programOf(gProgFs, kGroupProgFs, fs, fsBindings, fsRanges, fsUbos, fsProgram,
                  spFsCtrlReg0(uint32_t(fs.k.maxReg + 1), uint32_t(fs.k.maxHalfReg + 1), fs.k.branchstackHw, fsThreads, fs.totalIn != 0, fs.needFullQuad != 0,
                               fs.needPixlod != 0, fs.k.earlyPreamble, fs.k.mergedRegs),
                  REG_A6XX_SP_FS_CTRL_REG0, REG_A6XX_SP_FS_INSTRLEN, REG_A6XX_SP_FS_OBJ_FIRST_EXEC_OFFSET, REG_A6XX_SP_FS_PVT_MEM_HW_STACK_OFFSET);
    }
    // 10b. the FS's textures and samplers, Gallium's FS_TEX group in its order (fd6_texture.cc:593-687): the samplers into
    // SB6_FS_TEX as ST6_SHADER (16 bytes a unit), their pointer, the textures as ST6_CONSTANTS (64), their pointer, the
    // count; SP_FS_TEX_COUNT 0 without textures, so that no earlier owner's count is left (the register is context state).
    // SP_FS_CONFIG's NTEX and NSAMP (step 9) stay ir3's num_samp, as compute leaves SP_CS_CONFIG's.
    if (o.fsTextures) {
        if (fsTex.numTex != 0) {
            uint32_t w[3] = {loadState6_0(0, ST6_SHADER, SS6_INDIRECT, SB6_FS_TEX, fsTex.numSamp), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(table + kFsTexSampAt)),
                             CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t((table + kFsTexSampAt) >> 32))};
            stream.packet(CP_LOAD_STATE6_FRAG, w, 3);
            reg64(stream, REG_A6XX_SP_FS_TEX_SAMP, table + kFsTexSampAt);
            uint32_t t[3] = {loadState6_0(0, ST6_CONSTANTS, SS6_INDIRECT, SB6_FS_TEX, fsTex.numTex), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(table + kFsTexConstAt)),
                             CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t((table + kFsTexConstAt) >> 32))};
            stream.packet(CP_LOAD_STATE6_FRAG, t, 3);
            reg64(stream, REG_A6XX_SP_FS_TEX_CONST, table + kFsTexConstAt);
        }
        reg(stream, REG_A6XX_SP_FS_TEX_COUNT, fsTex.numTex);
    }
    // 10c. the VS's, the same group by CP_LOAD_STATE6_GEOM into SB6_VS_TEX (fd6_texture.cc's VS_TEX); its count as well
    // written 0 without textures, so that no earlier owner's stays
    if (o.vsTextures) {
        if (vsTex.numTex != 0) {
            uint32_t w[3] = {loadState6_0(0, ST6_SHADER, SS6_INDIRECT, SB6_VS_TEX, vsTex.numSamp), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(table + kVsTexSampAt)),
                             CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t((table + kVsTexSampAt) >> 32))};
            stream.packet(CP_LOAD_STATE6_GEOM, w, 3);
            reg64(stream, REG_A6XX_SP_VS_TEX_SAMP, table + kVsTexSampAt);
            uint32_t t[3] = {loadState6_0(0, ST6_CONSTANTS, SS6_INDIRECT, SB6_VS_TEX, vsTex.numTex), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(table + kVsTexConstAt)),
                             CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t((table + kVsTexConstAt) >> 32))};
            stream.packet(CP_LOAD_STATE6_GEOM, t, 3);
            reg64(stream, REG_A6XX_SP_VS_TEX_CONST, table + kVsTexConstAt);
        }
        reg(stream, REG_A6XX_SP_VS_TEX_COUNT, vsTex.numTex);
    }
    // 11. the vertex fetch with no attributes (tu6_emit_vs, tu_shader.cc:1902-1967; fd6 emit_vs_system_values,
    // fd6_program.cc:510-556): PC/VFD_MULTIVIEW_CNTL 0, VFD_CONTROL_0 0 (no fetches, no decodes), VFD_CONTROL_1 with the
    // VS's vertex and instance id registers (kRegidNone for the rest), the HS/DS/GS id registers all kRegidNone
    // (VFD_CONTROL_2..5 for NULL stages, :1972-2036), VFD_CONTROL_6 0 (no primitive id), VFD_INDEX_OFFSET = vertexStart
    // (added to the vertex id through the static VFD_ADD_OFFSET.VERTEX: Metal's [[vertex_id]] includes it), the instance
    // start 0, PC_RESTART_INDEX all ones (fd6_draw.cc:416-422)
    // With [[stage_in]] attributes: VFD_CONTROL_0 counts them, the decode and destination tables follow by attribute,
    // each used fetch by Metal buffer index (BASE, SIZE to the bound end, STRIDE); the 32 fetch sizes were zeroed at the
    // batch start, so an unused fetch reads nothing (fd6_emit.cc:1056-1059).
    if (o.vfd) {
        // the VFD group: its control registers and the attributes' decode, a function of the program and the vertex descriptor's fetch
        // (what the draw's own buffers give each fetch -- base, size, stride -- and the index offsets stay with the draw)
        bool gVfd = true;
        {
            uint32_t k[2 + 3 * kMaxVertexAttributes];
            uint32_t n = 0;
            k[n++] = fetch.count;
            k[n++] = draw.indexBuffer != nullptr && draw.indexType == 0 ? 0xffffu : 0xffffffffu;
            for (uint32_t loc = 0; loc < fetch.count; loc++) {
                k[n++] = fetch.decode[loc];
                k[n++] = fetch.stepRate[loc];
                k[n++] = fetch.dest[loc];
            }
            gVfd = ask(kGroupVfd, true, k, n * 4);
        }
        pm4::Stream& vf = sinkOf(kGroupVfd);
        if (gVfd) {
        reg(vf, REG_A6XX_PC_MULTIVIEW_CNTL, 0);
        reg(vf, REG_A6XX_VFD_MULTIVIEW_CNTL, 0);
        regs(vf, REG_A6XX_VFD_CONTROL_0,
             {A6XX_VFD_CONTROL_0_FETCH_CNT(fetch.count) | A6XX_VFD_CONTROL_0_DECODE_CNT(fetch.count),
              vfdControl1(vs.vertexIdRegid, vs.instanceIdRegid, kRegidNone, kRegidNone), vfdControl2None(), vfdControl3None(), vfdControl4None(),
              vfdControl5None(), 0});
        if (fetch.count != 0) {
            uint32_t dec[2 * kMaxVertexAttributes], dst[kMaxVertexAttributes];
            for (uint32_t loc = 0; loc < fetch.count; loc++) {
                dec[2 * loc] = fetch.decode[loc];
                dec[2 * loc + 1] = fetch.stepRate[loc];
                dst[loc] = fetch.dest[loc];
            }
            vf.registers(REG_A6XX_VFD_DECODE_INSTR, dec, 2 * fetch.count);
            vf.registers(REG_A6XX_VFD_DEST_CNTL_INSTR, dst, fetch.count);
        }
        reg(vf, REG_A6XX_PC_RESTART_INDEX, draw.indexBuffer != nullptr && draw.indexType == 0 ? 0xffffu : 0xffffffffu);
        }
        done(kGroupVfd);
        if (fetch.count != 0) {
            for (uint32_t bi = 0; bi < kMaxVertexBuffers; bi++) {
                if ((fetch.usedMask & (1u << bi)) == 0) continue;
                regs(stream, regVfdFetchBase(bi), {uint32_t(fetch.base[bi]), uint32_t(fetch.base[bi] >> 32), fetch.size[bi], fetch.stride[bi]});
            }
        }
        // the vertex id's offset (an indexed draw's base vertex) and the first instance, as tu6_emit_vs_params writes
        // them (tu_cmd_buffer.cc:6178-6180): the fetch of per-instance attributes starts there, while the instance id
        // the VS reads stays zero based and Metal's base is added from the driver params below; the restart index the
        // index type's all-ones (vk_index_to_restart: 0xffff for 16-bit indices, tu_cmd_buffer.cc:2840-2862)
        regs(stream, REG_A6XX_VFD_INDEX_OFFSET, {draw.indexBuffer != nullptr ? uint32_t(draw.baseVertex) : draw.vertexStart, draw.baseInstance});
    }
    // 12. the VPC link (tu6_emit_vpc, tu_pipeline.cc:890-1070; fd6 emit_vpc, fd6_program.cc:558-908) from render::link's
    // result: SP_VS_OUT_REG two entries a register, SP_VS_VPC_DST_REG four locations a register, VPC_VS_PACK (stride,
    // position location, no point size), the clip and layer registers with every location 0xff and both _V2 copies,
    // GRAS_VS_CL_CNTL and GRAS_VS_LAYER_CNTL 0, PC_VS_OUT_CNTL's stride, SP_VS_PRIMITIVE_CNTL.OUT, the eight interp and
    // eight replace-mode registers all written (fd6's form, emit_interp_state :1365-1370; turnip writes none without
    // varyings and a stale PS_REPL from the window server's RECTLIST blit would corrupt the first varying draw),
    // PC_PS_CNTL 0, and stream-out off as tu6_setup_streamout writes it (tu_pipeline.cc:496-512; type-4 here, not
    // CP_CONTEXT_REG_BUNCH)
    if (gLink && o.vpc) {
        for (uint32_t i = 0; i < (link.cnt + 1) / 2; i++) {
            const Linkage::Var& a = link.var[2 * i];
            const bool hasB = 2 * i + 1 < link.cnt;
            const Linkage::Var& b = link.var[hasB ? 2 * i + 1 : 2 * i];
            reg(sl, regSpVsOutReg(i), spVsOutReg(a.regid, a.compmask, hasB ? b.regid : 0u, hasB ? b.compmask : 0u));
        }
        for (uint32_t i = 0; i < (link.cnt + 3) / 4; i++) {
            uint32_t loc[4] = {0, 0, 0, 0};
            for (uint32_t j = 0; j < 4 && 4 * i + j < link.cnt; j++) loc[j] = link.var[4 * i + j].loc;
            reg(sl, regSpVsVpcDstReg(i), spVsVpcDstReg(loc[0], loc[1], loc[2], loc[3]));
        }
        reg(sl, REG_A6XX_VPC_VS_PACK, vpcVsPack(link.maxLoc, link.positionLoc, link.psizeLoc));
        reg(sl, REG_A6XX_VPC_VS_CLIP_CNTL, vpcVsClipCntl(0));
        reg(sl, REG_A6XX_VPC_VS_CLIP_CNTL_V2, vpcVsClipCntl(0));
        reg(sl, REG_A6XX_GRAS_VS_CL_CNTL, grasVsClCntl(0, 0));
        reg(sl, REG_A6XX_PC_VS_OUT_CNTL, pcVsOutCntl(link.maxLoc, link.psizeLoc != kLocNone));
        reg(sl, REG_A6XX_SP_VS_PRIMITIVE_CNTL, spVsPrimitiveCntl(link.cnt));
        reg(sl, REG_A6XX_VPC_VS_LAYER_CNTL, vpcVsLayerCntl());
        reg(sl, REG_A6XX_VPC_VS_LAYER_CNTL_V2, vpcVsLayerCntl());
        reg(sl, REG_A6XX_GRAS_VS_LAYER_CNTL, 0);
        sl.registers(regVpcVaryingInterpMode(0), link.interpMode, kVpcVaryingRegs);
        sl.registers(regVpcVaryingPsReplMode(0), link.psReplMode, kVpcVaryingRegs);
        reg(sl, REG_A6XX_PC_PS_CNTL, 0);
        reg(sl, REG_A6XX_VPC_SO_CNTL, 0);
        reg(sl, REG_A6XX_VPC_SO_STREAM_CNTL, 0);
        reg(sl, REG_A6XX_PC_SO_STREAM_CNTL, 0);
    }
    // 13. the FS's inputs (tu6_emit_fs_inputs, tu_shader.cc:1627-1812; fd6 emit_fs_inputs, fd6_program.cc:921-1112):
    // SP_FS_PREFETCH_CNTL with no prefetch commands and IJ_WRITE_DISABLE when no perspective pixel barycentric is read;
    // the five HLSQ_CONTROL registers (PRIMALLOCTHRESHOLD 7 for this chip; the regids, kRegidNone where unread; the ij
    // registers in ir3_bary order into the register fields' order); HLSQ_FS_CNTL_0; GRAS_CNTL and RB_RENDER_CONTROL0
    // with the same IJ bits and COORD_MASK (IJ_LINEAR_PIXEL also when the FS reads its face or its coordinate: need_size,
    // :1747-1756), RB_RENDER_CONTROL0's UNK10 with varyings, RB_RENDER_CONTROL1 from the face/sample regids; the
    // sample registers 0; VPC_VAR_DISABLE[0..3] = ~varmask; VPC_CNTL_0 with NUMNONPOSVAR = total_in
    const bool needSize = validReg(fs.faceRegid) || fs.fragcoordCompmask != 0;
    const uint32_t ijbits = ijBits(ij, needSize, false);
    if (gLink && o.fsInputs) {
        {
            // with the prefetch commands after it in the same pkt4 (fd6 emit_fs_inputs, fd6_program.cc:947-971; A6XX keeps the
            // slots in the command, no SP_FS_BINDLESS_PREFETCH_CMD)
            uint32_t w[1 + kMaxSamplerPrefetch];
            w[0] = spFsPrefetchCntl(fs.numSamplerPrefetch, !validReg(ij[IJ_PERSP_PIXEL]), fs.prefetchEndOfQuad != 0);
            for (uint32_t i = 0; i < fs.numSamplerPrefetch; i++) {
                const SamplerPrefetch& pf = fs.prefetch[i];
                w[1 + i] = spFsPrefetchCmd(pf.src, pf.sampId, pf.texId, pf.dst, pf.wrmask, pf.half != 0, pf.cmd);
            }
            sl.registers(REG_A6XX_SP_FS_PREFETCH_CNTL, w, 1 + fs.numSamplerPrefetch);
        }
        regs(sl, REG_A6XX_HLSQ_CONTROL_1_REG,
             {hlsqControl1Reg(), hlsqControl2Reg(fs.faceRegid, fs.sampleIdRegid, fs.sampleMaskInRegid, ij[IJ_PERSP_CENTER_RHW]),
              hlsqControl3Reg(ij[IJ_PERSP_PIXEL], ij[IJ_LINEAR_PIXEL], ij[IJ_PERSP_CENTROID], ij[IJ_LINEAR_CENTROID]),
              hlsqControl4Reg(ij[IJ_PERSP_SAMPLE], ij[IJ_LINEAR_SAMPLE], fs.fragCoordRegid, validReg(fs.fragCoordRegid) ? fs.fragCoordRegid + 2 : kRegidNone),
              hlsqControl5Reg()});
        reg(sl, REG_A6XX_HLSQ_FS_CNTL_0, hlsqFsCntl0(fsThreads, fs.totalIn != 0));
        reg(sl, REG_A6XX_GRAS_CNTL, grasCntl(ijbits, fs.fragcoordCompmask));
        regs(sl, REG_A6XX_RB_RENDER_CONTROL0,
             {rbRenderControl0(ijbits, fs.fragcoordCompmask, fs.totalIn != 0),
              rbRenderControl1(validReg(fs.faceRegid), validReg(fs.sampleIdRegid), validReg(fs.sampleMaskInRegid), validReg(ij[IJ_PERSP_CENTER_RHW]))});
        reg(sl, REG_A6XX_RB_SAMPLE_CNTL, 0);
        reg(sl, REG_A6XX_GRAS_LRZ_PS_INPUT_CNTL, 0);
        reg(sl, REG_A6XX_GRAS_SAMPLE_CNTL, 0);
        uint32_t disable[kVpcVarDisableRegs];
        for (uint32_t i = 0; i < kVpcVarDisableRegs; i++) disable[i] = vpcVarDisable(link.varmask[i]);
        sl.registers(regVpcVarDisable(0), disable, kVpcVarDisableRegs);
        reg(sl, REG_A6XX_VPC_CNTL_0, vpcCntl0(fs.totalIn, kLocNone, fs.totalIn != 0, kLocNone));
    }
    // 14. the FS's outputs (tu6_emit_fs_outputs, tu_shader.cc:1816-1898; fd6 emit_fs_outputs :1114-1184 and
    // build_prog_fb_rast, fd6_emit.cc:302-350): SP_FS_OUTPUT_CNTL0 with no depth/sample-mask/stencil register, MRT 1 in
    // both CNTL1 copies, SP_FS_OUTPUT_REG[0] the colour register, RENDER_COMPONENTS 0xf for the one target in both
    // copies, RB_FS_OUTPUT_CNTL0 0 (nothing but colour is written)
    // (with MRT n and SP_FS_OUTPUT_REG[0 .. n-1] for an FS that writes n targets: the registers run on from CNTL1)
    if (gLink && o.fsOutputs) {
        // (the components of a slot drawn as unwritten -- no attachment for it in this pass -- taken out of the link's)
        uint32_t components = link.mrtComponents;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            if (fs.colorRegid[i] == kRegidNone) components &= ~(0xfu << (4 * i));
        }
        // (a depth written by the stage, into a pass with a depth attachment: its register, and FRAG_WRITES_Z, as
        // tu6_emit_fs_outputs sets them for a stage writing FRAG_RESULT_DEPTH)
        const bool fragDepth = fs.depthRegid != kRegidNone && pass.depth != nullptr;
        uint32_t out[3 + kMaxColorOutputs] = {components, spFsOutputCntl0(fragDepth ? fs.depthRegid : kRegidNone, kRegidNone, kRegidNone, dual),
                                              A6XX_SP_FS_OUTPUT_CNTL1_MRT(numRt)};
        uint32_t nOut = 3;
        for (uint32_t i = 0; i < numOut; i++) out[nOut++] = spFsOutputReg(fs.colorRegid[i], fs.colorHalf[i] != 0);
        sl.registers(REG_A6XX_SP_FS_RENDER_COMPONENTS, out, nOut);
        regs(sl, REG_A6XX_RB_FS_OUTPUT_CNTL0, {(fragDepth ? A6XX_RB_FS_OUTPUT_CNTL0_FRAG_WRITES_Z : 0u) | (dual ? A6XX_RB_FS_OUTPUT_CNTL0_DUAL_COLOR_IN_ENABLE : 0u),
                                                   A6XX_RB_FS_OUTPUT_CNTL1_MRT(numRt), components});
    }
    // 15. the rasterizer (tu6_emit_rast, tu_pipeline.cc:3120-3218; fd6_rasterizer.cc:22-140): GRAS_CL_CNTL with Metal's
    // [0, 1] depth (ZERO_GB_SCALE_Z) and VP_CLIP_CODE_IGNORE (0xc0, turnip's for Vulkan); GRAS_SU_CNTL the draw's cull
    // (MTLCullMode Front/Back as CULL_FRONT/CULL_BACK) and its front face: FRONT_CW for Metal's Clockwise. Measured, not
    // reasoned: the negative y scale did suggest the opposite, and probe 9cu found every case inverted that way -- T1,
    // counter-clockwise in Metal's NDC, is removed by a back cull only with FRONT_CW set. The facing is judged before the
    // y flip; half-pixel rectangular lines (0x2010); filled polygons in VPC and PC;
    // PC_RASTER_CNTL and VPC_UNKNOWN_9107 0; point size 1 with turnip's limits; polygon offsets 0; the four shading-rate
    // registers 0 (has_legacy_pipeline_shading_rate); GRAS_SC_CNTL for sysmem (:3351-3380); PC_PRIMITIVE_CNTL_0 0 (the
    // first vertex provokes, no restart)
    done(kGroupLink);
    bool gRast = o.rast;
    if (gRast) {
        const uint32_t k[5] = {draw.cullMode, draw.winding, draw.indexBuffer != nullptr ? 1u : 0u, ordered ? 1u : 0u, orderedSysmem ? 1u : 0u};
        gRast = ask(kGroupRast, false, k, sizeof k);
    }
    pm4::Stream& rs = sinkOf(kGroupRast);
    if (gRast) {
        reg(rs, REG_A6XX_GRAS_CL_CNTL, grasClCntl());
        reg(rs, REG_A6XX_GRAS_SU_CNTL, grasSuCntl(draw.cullMode == 1, draw.cullMode == 2, draw.winding == 0));
        reg(rs, REG_A6XX_VPC_POLYGON_MODE, A6XX_VPC_POLYGON_MODE_MODE(POLYMODE6_TRIANGLES));
        reg(rs, REG_A6XX_PC_POLYGON_MODE, A6XX_PC_POLYGON_MODE_MODE(POLYMODE6_TRIANGLES));
        reg(rs, REG_A6XX_PC_RASTER_CNTL, 0);
        reg(rs, REG_A6XX_VPC_UNKNOWN_9107, 0);
        regs(rs, REG_A6XX_GRAS_SU_POINT_MINMAX, {grasSuPointMinmax(1, 0xffc0), grasSuPointSize(16)});
        regs(rs, REG_A6XX_GRAS_SU_POLY_OFFSET_SCALE, {0, 0, 0});
        reg(rs, REG_A6XX_RB_UNKNOWN_8A00, 0);
        reg(rs, REG_A6XX_RB_UNKNOWN_8A10, 0);
        reg(rs, REG_A6XX_RB_UNKNOWN_8A20, 0);
        reg(rs, REG_A6XX_RB_UNKNOWN_8A30, 0);
        // a framebuffer fetch in raster order, as Metal's programmable blending reads: the rasterizer holds back a
        // fragment over one not yet written and flushes between them (turnip's rasterization_order_attachment_access,
        // tu_pipeline.cc:3351-3380 and 3955-3983: FLUSH_PER_OVERLAP_AND_OVERWRITE in sysmem, FLUSH_PER_OVERLAP in GMEM)
        reg(rs, REG_A6XX_GRAS_SC_CNTL,
            ordered         ? A6XX_GRAS_SC_CNTL_CCUSINGLECACHELINESIZE(2) | A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE(FLUSH_PER_OVERLAP)
            : orderedSysmem ? A6XX_GRAS_SC_CNTL_CCUSINGLECACHELINESIZE(2) | A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE(FLUSH_PER_OVERLAP_AND_OVERWRITE)
                            : grasScCntlSysmem());
        // primitive restart on for an indexed draw (Metal restarts at the all-ones index; tu6_draw_common's primitive_restart,
        // :5851-5862, which is off for a draw without indices, where the index register would be stale)
        reg(rs, REG_A6XX_PC_PRIMITIVE_CNTL_0, draw.indexBuffer != nullptr ? A6XX_PC_PRIMITIVE_CNTL_0_PRIMITIVE_RESTART : 0u);
    }
    if (o.rast) done(kGroupRast);
    // 16. the viewport and the scissors (tu6_emit_viewport, tu_pipeline.cc:2432-2540; tu6_emit_scissor :2657-2688):
    // GRAS_CL_VPORT[0]'s six floats with Metal's NEGATIVE y scale (viewportWords: NDC y up, row 0 at the top -- reasoning
    // from the convention, which the probe's orientation line measures), the viewport scissor as the viewport's integer
    // rectangle with BR inclusive, the Z clamps znear..zfar in both GRAS and RB, the guardband from the offsets and scales
    // (fd_calc_guardband; MAX_GB for a 64x64 viewport), the screen scissor as Metal's scissor rectangle (the whole target
    // when none), BR inclusive (both witnesses: the fd6 'off by one' in a6xx-draw.md was spurious)
    if (o.viewportScissor) {
        bool gView = true;
        {
            const double k[6] = {vp.x, vp.y, vp.width, vp.height, vp.znear, vp.zfar};
            gView = ask(kGroupViewport, false, k, sizeof k);
        }
        pm4::Stream& vw = sinkOf(kGroupViewport);
        if (gView) {
        const ViewportWords v = viewportWords(vp.x, vp.y, vp.width, vp.height, vp.znear, vp.zfar);
        regs(vw, regGrasClVport(REG_A6XX_GRAS_CL_VPORT_XOFFSET, 0), {v.xoffset, v.xscale, v.yoffset, v.yscale, v.zoffset, v.zscale});
        const uint32_t vx0 = uint32_t(std::max(0.0, std::floor(vp.x))), vy0 = uint32_t(std::max(0.0, std::floor(vp.y)));   // (clamped to the window)
        const uint32_t vx1 = std::min(W, uint32_t(std::ceil(vp.x + vp.width))) - 1, vy1 = std::min(H, uint32_t(std::ceil(vp.y + vp.height))) - 1;
        regs(vw, regGrasScViewportScissor(REG_A6XX_GRAS_SC_VIEWPORT_SCISSOR_TL, 0), {scissorXY(vx0, vy0), scissorXY(vx1, vy1)});
        const float zmin = float(std::min(vp.znear, vp.zfar)), zmax = float(std::max(vp.znear, vp.zfar));
        regs(vw, regGrasClZClamp(REG_A6XX_GRAS_CL_Z_CLAMP_MIN, 0), {fui(zmin), fui(zmax)});
        reg(vw, REG_A6XX_GRAS_CL_GUARDBAND_CLIP_ADJ, guardbandClipAdj(vp.x + vp.width / 2, vp.width / 2, vp.y + vp.height / 2, -vp.height / 2));
        regs(vw, REG_A6XX_RB_Z_CLAMP_MIN, {fui(zmin), fui(zmax)});
        }
        done(kGroupViewport);
        regs(stream, regGrasScScreenScissor(REG_A6XX_GRAS_SC_SCREEN_SCISSOR_TL, 0), {scissorXY(sc.x, sc.y), scissorXY(sc.x + sc.width - 1, sc.y + sc.height - 1)});
    }
    // 17. blending off, depth and stencil off (tu_pipeline.cc:2980-3062, 3240-3331; fd6_blend.cc:45-150; fd6_zsa.cc):
    // SP_BLEND_CNTL UNK8 (both pipelines; r3d 0), RB_BLEND_CNTL with every sample and turnip's INDEPENDENT_BLEND,
    // RB_MRT_CONTROL[0] the four-component write mask alone (0x780: turnip's ROP_CLEAR in the inert ROP_CODE field, not
    // fd6's ROP_COPY), RB_MRT_BLEND_CONTROL[0] 0, the blend constant 0, the alpha test off, the depth and stencil
    // registers 0 (EARLY_Z depth plane as r3d; pipelines with depth off write LATE_Z), Z bounds 0..1
    if (o.blendZsa && doBlend) {
        pm4::Stream& bz = sinkOf(kGroupBlend);
        // (ENABLE_BLEND is a mask of the targets that blend, one bit each; RB_MRT_CONTROL / BLEND_CONTROL per target)
        reg(bz, REG_A6XX_SP_BLEND_CNTL,
            A6XX_SP_BLEND_CNTL_ENABLE_BLEND(blendMask) | A6XX_SP_BLEND_CNTL_UNK8 | (dual ? A6XX_SP_BLEND_CNTL_DUAL_COLOR_IN_ENABLE : 0u));
        reg(bz, REG_A6XX_RB_BLEND_CNTL,
            rbBlendCntl(true) | A6XX_RB_BLEND_CNTL_ENABLE_BLEND(blendMask) | (dual ? A6XX_RB_BLEND_CNTL_DUAL_COLOR_IN_ENABLE : 0u));
        for (uint32_t i = 0; i < numRt; i++) {
            regs(bz, regRbMrt(REG_A6XX_RB_MRT_CONTROL, i), {blends[i].mrtControl, blends[i].mrtBlendControl});
        }
        // the blend constants as floats (tu6_emit_blend_constants), RB_ALPHA_CONTROL 0 after them
        regs(bz, REG_A6XX_RB_BLEND_RED_F32, {fui(draw.blendColor[0]), fui(draw.blendColor[1]), fui(draw.blendColor[2]), fui(draw.blendColor[3]), 0});
        // the depth test (tu6_emit_depth_stencil, tu_pipeline.cc:3300-3332: Z_READ with the test, Z_WRITE only with it)
        // and the Z mode (tu6_build_depth_plane_z_mode, tu_cmd_buffer.cc:5538-5583: LATE_Z with the test off or a kill
        // that writes depth, EARLY_Z otherwise); with no depth attachment r3d's zeros and EARLY_Z, as measured
        const bool stencilWrites = st.enabled && (st.front.writeMask != 0 || st.back.writeMask != 0);
        const a6xx_ztest_mode zmode = pass.depth == nullptr ? A6XX_EARLY_Z
                                      : (!depthTest && !st.enabled) || (fs.hasKill && (draw.depth.write || stencilWrites)) || fs.depthRegid != kRegidNone
                                          ? A6XX_LATE_Z
                                          : A6XX_EARLY_Z;
        const uint32_t depthCntl = pass.depth == nullptr ? 0u
                                   : (depthTest ? A6XX_RB_DEPTH_CNTL_Z_TEST_ENABLE | A6XX_RB_DEPTH_CNTL_Z_READ_ENABLE : 0u) |
                                         (depthTest && draw.depth.write ? A6XX_RB_DEPTH_CNTL_Z_WRITE_ENABLE : 0u) |
                                         A6XX_RB_DEPTH_CNTL_ZFUNC(adreno_compare_func(draw.depth.compare));
        regs(bz, REG_A6XX_RB_DEPTH_PLANE_CNTL, {A6XX_RB_DEPTH_PLANE_CNTL_Z_MODE(zmode), depthCntl});   // ..., RB_DEPTH_CNTL
        regs(bz, REG_A6XX_GRAS_SU_DEPTH_CNTL, {depthTest && pass.depth != nullptr ? A6XX_GRAS_SU_DEPTH_CNTL_Z_TEST_ENABLE : 0u,
                                                  st.enabled ? A6XX_GRAS_SU_STENCIL_CNTL_STENCIL_ENABLE : 0u});   // ..., GRAS_SU_STENCIL_CNTL
        reg(bz, REG_A6XX_GRAS_SU_DEPTH_PLANE_CNTL, A6XX_GRAS_SU_DEPTH_PLANE_CNTL_Z_MODE(zmode));
        // the stencil test (tu6_emit_stencil_*, tu_pipeline.cc: both faces enabled and read, each face's function and
        // three operations; the references, read masks and write masks front | back << 8)
        if (st.enabled) {
            const StencilFace &f = st.front, &bk = st.back;
            reg(bz, REG_A6XX_RB_STENCIL_CONTROL,
                A6XX_RB_STENCIL_CONTROL_STENCIL_ENABLE | A6XX_RB_STENCIL_CONTROL_STENCIL_ENABLE_BF | A6XX_RB_STENCIL_CONTROL_STENCIL_READ |
                    A6XX_RB_STENCIL_CONTROL_FUNC(adreno_compare_func(f.compare)) | A6XX_RB_STENCIL_CONTROL_FAIL(adreno_stencil_op(f.stencilFail)) |
                    A6XX_RB_STENCIL_CONTROL_ZPASS(adreno_stencil_op(f.pass)) | A6XX_RB_STENCIL_CONTROL_ZFAIL(adreno_stencil_op(f.depthFail)) |
                    A6XX_RB_STENCIL_CONTROL_FUNC_BF(adreno_compare_func(bk.compare)) | A6XX_RB_STENCIL_CONTROL_FAIL_BF(adreno_stencil_op(bk.stencilFail)) |
                    A6XX_RB_STENCIL_CONTROL_ZPASS_BF(adreno_stencil_op(bk.pass)) | A6XX_RB_STENCIL_CONTROL_ZFAIL_BF(adreno_stencil_op(bk.depthFail)));
            regs(bz, REG_A6XX_RB_STENCILREF, {(st.frontReference & 0xffu) | (st.backReference & 0xffu) << 8, (f.readMask & 0xffu) | (bk.readMask & 0xffu) << 8,
                                                  (f.writeMask & 0xffu) | (bk.writeMask & 0xffu) << 8});
        } else {
            reg(bz, REG_A6XX_RB_STENCIL_CONTROL, 0);
            regs(bz, REG_A6XX_RB_STENCILREF, {0, 0, 0});   // ..., RB_STENCILMASK, RB_STENCILWRMASK
        }
        regs(bz, REG_A6XX_RB_Z_BOUNDS_MIN, {fui(0.0f), fui(1.0f)});
    }
    if (o.blendZsa) done(kGroupBlend);
    // 18. the draw (r3d_run, tu_clear_blit.cc:1661-1670; tu_CmdDraw :6209-6227; fd6 draw_emit, fd6_draw.cc:170-180):
    // CP_DRAW_INDX_OFFSET's 3-word form, the indices generated (AUTO_INDEX), IGNORE_VISIBILITY as r3d (the pipelines'
    // USE_VISIBILITY under visCullUse: with CP_SET_VISIBILITY_OVERRIDE 1 either should draw; unmeasured), one instance
    // An indexed draw is the 7-word form (tu_CmdDrawIndexed, :6291-6297): DI_SRC_SEL_DMA with the index size, the
    // instances, the index count, FIRST_INDX 0 (the offset is in the base), the index buffer's address past the offset,
    // and MAX_INDICES, how many indices it holds from there (the CP reads none past it)
    // an occlusion query (turnip's emit_begin_occlusion_query, A6XX path): the word zeroed when the encoder first counts
    // into it, then the running sample count's snapshot before the draw; after it the second snapshot, a wait for both
    // to land, and the word += end - begin
    const bool counting = draw.visibilityMode != 0;
    const uint64_t snapshots = table + kTableVisibilityAt;
    uint64_t result = 0;
    if (counting) {
        result = draw.visibility->gpuAddress() + draw.visibilityOffset;
        if (draw.visibilityReset) {
            uint32_t w[4] = {uint32_t(result), uint32_t(result >> 32), 0, 0};
            stream.packet(pm4::kMemWrite, w, 4);
        }
        reg(stream, REG_A6XX_RB_SAMPLE_COUNT_CONTROL, A6XX_RB_SAMPLE_COUNT_CONTROL_COPY);
        reg64(stream, REG_A6XX_RB_SAMPLE_COUNT_ADDR, snapshots);
        event(stream, ZPASS_DONE);
    }
    if (indirect) {
        // tu_CmdDrawIndirect / tu_CmdDrawIndexedIndirect (tu_cmd_buffer.cc:6385-6423): one draw, the CP reading its
        // words, setting VFD_INDEX_OFFSET and VFD_INSTANCE_START_OFFSET, and writing the VS's params at DST_OFF
        const uint64_t args = draw.indirect->gpuAddress() + draw.indirectOffset;
        const uint32_t dstOff = vs.k.driverParamsOffsetVec4 > 0 ? uint32_t(vs.k.driverParamsOffsetVec4) : 0;
        if (draw.indexBuffer != nullptr) {
            const uint64_t base = draw.indexBuffer->gpuAddress() + draw.indexOffset;
            uint32_t w[9] = {drawIndxOffset0(prim, DI_SRC_SEL_DMA, o.visCullUse ? USE_VISIBILITY : IGNORE_VISIBILITY) |
                                 CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(draw.indexType == 0 ? INDEX4_SIZE_16_BIT : INDEX4_SIZE_32_BIT),
                             drawIndirectMulti1(INDIRECT_OP_INDEXED, dstOff), 1, uint32_t(base), uint32_t(base >> 32), uint32_t(maxIndices),
                             uint32_t(args), uint32_t(args >> 32), 20};
            stream.packet(CP_DRAW_INDIRECT_MULTI, w, 9);
        } else {
            uint32_t w[6] = {drawIndxOffset0(prim, DI_SRC_SEL_AUTO_INDEX, o.visCullUse ? USE_VISIBILITY : IGNORE_VISIBILITY),
                             drawIndirectMulti1(INDIRECT_OP_NORMAL, dstOff), 1, uint32_t(args), uint32_t(args >> 32), 16};
            stream.packet(CP_DRAW_INDIRECT_MULTI, w, 6);
        }
    } else if (draw.indexBuffer != nullptr) {
        const uint64_t base = draw.indexBuffer->gpuAddress() + draw.indexOffset;
        uint32_t w[7] = {drawIndxOffset0(prim, DI_SRC_SEL_DMA, o.visCullUse ? USE_VISIBILITY : IGNORE_VISIBILITY) |
                             CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(draw.indexType == 0 ? INDEX4_SIZE_16_BIT : INDEX4_SIZE_32_BIT),
                         draw.instanceCount, draw.vertexCount, 0, uint32_t(base), uint32_t(base >> 32), uint32_t(maxIndices)};
        stream.packet(CP_DRAW_INDX_OFFSET, w, 7);
    } else {
        uint32_t w[3] = {drawIndxOffset0(prim, DI_SRC_SEL_AUTO_INDEX, o.visCullUse ? USE_VISIBILITY : IGNORE_VISIBILITY), draw.instanceCount, draw.vertexCount};
        stream.packet(CP_DRAW_INDX_OFFSET, w, 3);
    }
    if (counting) {
        // ZPASS_DONE's copy lands when the RB has it, not when the CP moves on: the end word is set to all ones first and
        // waited on until it is something else, as turnip does, before the CP reads it (on the phone, without that wait
        // every result came out as the count plus one and the same 0x204cc00e78bf7385)
        const uint64_t end = snapshots + kVisibilityEndAt;
        uint32_t ones[4] = {uint32_t(end), uint32_t(end >> 32), ~0u, ~0u};
        stream.packet(pm4::kMemWrite, ones, 4);
        stream.packet(pm4::kWaitMemWrites, nullptr, 0);
        reg(stream, REG_A6XX_RB_SAMPLE_COUNT_CONTROL, A6XX_RB_SAMPLE_COUNT_CONTROL_COPY);
        reg64(stream, REG_A6XX_RB_SAMPLE_COUNT_ADDR, end);
        event(stream, ZPASS_DONE);
        waitForWordNot(stream, end, ~0u);
        uint32_t w[9] = {CP_MEM_TO_MEM_0_DOUBLE | CP_MEM_TO_MEM_0_NEG_C, uint32_t(result), uint32_t(result >> 32), uint32_t(result), uint32_t(result >> 32),
                         uint32_t(end), uint32_t(end >> 32), uint32_t(snapshots), uint32_t(snapshots >> 32)};
        stream.packet(CP_MEM_TO_MEM, w, 9);
        stream.packet(pm4::kWaitMemWrites, nullptr, 0);
    }
    if (whole) {
        passTail(stream, table, o, pass.depth != nullptr);
    }
    clk.mark(phase::kEmit);
    return true;
}
}  // namespace

bool encode(pm4::Stream& stream, const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings,
            const Bindings& fsBindings, uint64_t vsProgram, uint64_t fsProgram, uint64_t table, uint8_t* tableCpu, std::string* why,
            const Options& o) {
    return encodeDraw(stream, program, pass, draw, vsBindings, fsBindings, vsProgram, fsProgram, table, tableCpu, why, o, true);
}

// --- GroupCache (render.hpp) ---
namespace {
inline uint64_t hashBytes(const void* p, size_t n, uint64_t h = 0x9e3779b97f4a7c15ull) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    for (; n >= 8; n -= 8, b += 8) {
        uint64_t v;
        memcpy(&v, b, 8);
        h = (h ^ v) * 0xff51afd7ed558ccdull;
        h ^= h >> 32;
    }
    uint64_t v = 0;
    if (n != 0) memcpy(&v, b, n);
    h = (h ^ v ^ (uint64_t(n) << 56)) * 0xc4ceb9fe1a85ec53ull;
    return h ^ (h >> 29);
}
}  // namespace

void GroupCache::begin() {
    for (int& p : pending_) p = kSame;
}

void GroupCache::setProgramKey(const void* key, size_t n, const void* vs, const void* fs, size_t stageBytes, const void* owner) {
    // (fd6_draw.cc draw_vbos: the program state is looked up again only when PROG_KEY is dirty. Here: the same Program as the
    // last draw's and the same key bytes -- the kernels' words, the blending, the samples, the options -- is the same program)
    if (owner != nullptr && sw::keyFast && programId_ < int(programCount_)) {
        const ProgramKey& k = programs_[size_t(programId_)];
        if (k.owner == owner && k.bytes.size() == n && memcmp(k.bytes.data(), key, n) == 0) return;
    }
    const uint64_t h = hashBytes(key, n);
    auto same = [&](const ProgramKey& k) {
        return k.hash == h && k.bytes.size() == n && memcmp(k.bytes.data(), key, n) == 0 && k.stages.size() == 2 * stageBytes &&
               memcmp(k.stages.data(), vs, stageBytes) == 0 && memcmp(k.stages.data() + stageBytes, fs, stageBytes) == 0;
    };
    if (programId_ < int(programCount_) && same(programs_[size_t(programId_)])) {   // (the last draw's program, most often)
        programs_[size_t(programId_)].owner = owner;
        return;
    }
    for (size_t i = 0; i < programCount_; i++) {
        if (same(programs_[i])) {
            programId_ = int(i);
            programs_[i].owner = owner;
            return;
        }
    }
    if (programCount_ >= kMaxPrograms) reset();   // (the entries name programs by number)
    if (programCount_ == programs_.size()) programs_.emplace_back();
    ProgramKey& k = programs_[programCount_];
    k.hash = h;
    k.bytes.assign(static_cast<const uint8_t*>(key), static_cast<const uint8_t*>(key) + n);
    k.stages.resize(2 * stageBytes);
    memcpy(k.stages.data(), vs, stageBytes);
    memcpy(k.stages.data() + stageBytes, fs, stageBytes);
    k.owner = owner;
    programId_ = int(programCount_++);
}

bool GroupCache::need(uint32_t g, bool withProgram, const void* extra, size_t n) {
    G& grp = g_[g];
    const int program = withProgram ? programId_ : -1;
    auto equal = [&](const Entry& e) { return e.program == program && e.key.size() == n && (n == 0 || memcmp(e.key.data(), extra, n) == 0); };
    // (phase counters, off with the rest of the phases: an ask, and a hit when the cache already holds the group's words)
    if (phase::on) phase::groupAsks++;
    if (grp.last >= 0 && size_t(grp.last) < grp.count && equal(grp.entries[size_t(grp.last)])) {
        pending_[g] = kSame;
        if (phase::on) phase::groupHits++;
        return false;
    }
    const uint64_t h = hashBytes(extra, n, 0x9e3779b97f4a7c15ull + uint64_t(program + 1));
    for (size_t i = 0; i < grp.count; i++) {
        if (grp.entries[i].hash == h && equal(grp.entries[i])) {
            pending_[g] = int(i);
            if (phase::on) phase::groupHits++;
            return false;
        }
    }
    pending_[g] = kNew;
    newHash_[g] = h;
    newProgram_[g] = program;
    newKey_[g].assign(static_cast<const uint8_t*>(extra), static_cast<const uint8_t*>(extra) + n);
    out[g].clear();
    return true;
}

namespace {
// STREAM's register writes as [reg, count, values...]*; false for a packet that is not one
bool flatten(const pm4::Stream& s, std::vector<uint32_t>* flat) {
    const std::vector<uint32_t>& w = s.words();
    for (size_t i = 0; i < w.size();) {
        const pm4::Header h = pm4::decodeOwn(w[i]);
        if (h.kind != pm4::Header::kRegisters) return false;
        flat->push_back(h.reg);
        flat->push_back(h.count);
        flat->insert(flat->end(), w.begin() + long(i) + 1, w.begin() + long(i) + 1 + h.count);
        i += 1 + h.count;
    }
    return true;
}
}  // namespace

const std::vector<uint32_t>& GroupCache::delta(G& grp, int from, int to) {
    Entry& dst = grp.entries[size_t(to)];
    for (size_t i = 0; i < dst.deltaCount; i++) {
        if (dst.deltas[i].from == from) return dst.deltas[i].wire;
    }
    // the registers the last key's words left, then the new key's, each written only if it differs (a thread's own shadow, emptied
    // after: a pass makes a few dozen of these, and a hash map of them was most of the draws' time)
    thread_local CommandBuffer::RegShadow held;
    thread_local pm4::Stream out;   // (and its own stream, emptied here and kept: its 2 KB made anew was an allocation a miss)
    out.clear();
    const Entry& src = grp.entries[size_t(from)];
    const std::vector<uint32_t>& before = src.words;
    const std::vector<uint32_t>& now = dst.words;
    // The packets that change the registers from one group's words to another's are a function of the two word lists and nothing
    // else, so they are remembered across passes, by the words (a hash first, then the words compared whole: exact). A pass starts
    // with empty entries and deltas -- its first draws find every (from, to) pair new -- yet CoreAnimation draws the same programs in
    // pass after pass, frame after frame: in a bench of passes of 6 draws the pairs were the same in every pass, and the register
    // by register work here (two passes over a group's 30 to 100 registers through the shadow) was the top of the profile, 40% of
    // a draw. A hit copies the packets (a few dozen words); a miss costs the hashes (made once, as the entry is). metal_delta_memo=0:
    // every pair worked out afresh, as before.
    struct Memo { uint64_t from = 0, to = 0; bool used = false; std::vector<uint32_t> fromWords, toWords, wire; };
    constexpr size_t kMemoSlots = 1024;
    thread_local std::vector<Memo> memo;
    Memo* slot = nullptr;
    if (sw::deltaMemo) {
        if (memo.empty()) memo.resize(kMemoSlots);
        slot = &memo[size_t((src.wordsHash * 0x9e3779b97f4a7c15ull ^ dst.wordsHash) >> 54) % kMemoSlots];
        if (slot->used && slot->from == src.wordsHash && slot->to == dst.wordsHash && slot->fromWords == before && slot->toWords == now) {
            if (dst.deltaCount == dst.deltas.size()) dst.deltas.emplace_back();
            Delta& d = dst.deltas[dst.deltaCount++];
            d.from = from;
            d.wire = slot->wire;
            return d.wire;
        }
    }
    auto remember = [&](const std::vector<uint32_t>& wire) {
        if (slot == nullptr) return;
        slot->from = src.wordsHash;
        slot->to = dst.wordsHash;
        slot->fromWords = before;
        slot->toWords = now;
        slot->wire = wire;
        slot->used = true;
    };
    for (size_t i = 0; i < before.size(); i += 2 + before[i + 1]) {
        for (uint32_t k = 0; k < before[i + 1]; k++) held.hold(before[i] + k, before[i + 2 + k]);
    }
    for (size_t i = 0; i < now.size(); i += 2 + now[i + 1]) {
        uint32_t runStart = 0, runLen = 0;
        auto flush = [&] {
            if (runLen == 0) return;
            out.registers(now[i] + runStart, &now[i + 2 + runStart], runLen);
            runLen = 0;
        };
        for (uint32_t k = 0; k < now[i + 1]; k++) {
            if (!held.hold(now[i] + k, now[i + 2 + k])) {
                if (runLen == 0) runStart = k;
                runLen++;
            } else {
                flush();
            }
        }
        flush();
    }
    held.clear();
    if (dst.deltaCount == dst.deltas.size()) dst.deltas.emplace_back();
    Delta& d = dst.deltas[dst.deltaCount++];
    d.from = from;
    d.wire.assign(out.words().begin(), out.words().end());
    remember(d.wire);
    return d.wire;
}

void GroupCache::emitOne(uint32_t g, pm4::Stream& to) {
    if (suppress) return;
    int p = pending_[g];
    if (p == kSame) return;
    pending_[g] = kSame;
    G& grp = g_[g];
    if (p == kNew) {
        thread_local std::vector<uint32_t> flat;   // (a thread's own, kept)
        flat.clear();
        if (!flatten(out[g], &flat)) {
            // (a group writes registers and nothing else; if one ever does not, it is written as it is, every draw)
            to.append(out[g].words().data(), out[g].words().size());
            grp.last = -1;
            return;
        }
        if (grp.count >= kMaxEntries) {
            grp.count = 0;
            grp.last = -1;
        }
        if (grp.count == grp.entries.size()) grp.entries.emplace_back();
        Entry& e = grp.entries[grp.count];
        e.words.assign(flat.begin(), flat.end());
        e.wordsHash = hashBytes(e.words.data(), e.words.size() * sizeof(uint32_t));
        e.hash = newHash_[g];
        e.program = newProgram_[g];
        e.key.swap(newKey_[g]);   // (the slot's old bytes' memory goes to the next key: need() assigns into it)
        e.wire.assign(out[g].words().begin(), out[g].words().end());
        e.deltaCount = 0;
        p = int(grp.count++);
    }
    const std::vector<uint32_t>& wire = grp.last < 0 ? grp.entries[size_t(p)].wire : delta(grp, grp.last, p);
    to.append(wire.data(), wire.size());
    grp.last = p;
}

void GroupCache::forget() {
    for (G& g : g_) g.last = -1;
    // (metal_key_fast: a refused draw's Program is not kept by the command buffer, so its address may come back as another's)
    for (size_t i = 0; i < programCount_; i++) programs_[i].owner = nullptr;
}

void GroupCache::reset() {
    // (the slots stay with their memory: only what is live is forgotten)
    for (G& g : g_) {
        g.count = 0;
        g.last = -1;
    }
    programCount_ = 0;
    programId_ = 0;
}

void GroupCache::swap(GroupCache& o) {
    std::swap(*this, o);
}

bool encodeInPass(pm4::Stream& stream, const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings,
                  const Bindings& fsBindings, uint64_t vsProgram, uint64_t fsProgram, uint64_t table, uint8_t* tableCpu, std::string* why,
                  const Options& o, const GmemPlan* gmem, bool afterFetch, GroupCache* groups) {
    return encodeDraw(stream, program, pass, draw, vsBindings, fsBindings, vsProgram, fsProgram, table, tableCpu, why, o, false, gmem, afterFetch, groups);
}

bool encodeBegin(pm4::Stream& stream, const RenderPass& pass, uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o, uint32_t skipClears,
                 const RenderPass* fillPass, uint32_t fill) {
    if (!checkTarget(pass, why)) {
        return false;
    }
    ClearWords clears[kMaxColorOutputs], fills[kMaxColorOutputs];
    if (!clearsOf(pass, clears, why) || (fill != 0 && !clearsOf(*fillPass, fills, why))) {
        return false;
    }
    tableStart(tableCpu);
    passStart(stream, windowOf(pass).first, windowOf(pass).second, table, o);
    clearAll(stream, pass, clears, table, skipClears);
    // (a Clear left for later by the pass before, which this one goes on from: its attachment loaded here, so filled first;
    // this pass clears nothing of its own there -- it loads -- so the attachment's flush word in the table is free)
    if (fill != 0) clearAll(stream, *fillPass, fills, table, ~fill);
    zsClears(stream, pass, table);
    return true;
}

void encodeEnd(pm4::Stream& stream, const RenderPass& pass, uint64_t table, const Options& o) { passTail(stream, table, o, pass.depth != nullptr); }

namespace {
uint32_t alignUp(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }
uint32_t divUp(uint32_t v, uint32_t d) { return (v + d - 1) / d; }
}  // namespace

bool eventResolvable(const FormatInfo& f) {
    return !f.srgb && !f.depth && (f.format == PixelFormat::kRGBA8Unorm || f.format == PixelFormat::kBGRA8Unorm);
}

bool tileResolveFits(const RenderPass& pass, uint32_t i, const Texture& to, uint32_t level) {
    const Attachment a = attachmentOf(pass, i);
    if (a.texture == nullptr || a.texture->samples() < 2 || !eventResolvable(a.texture->info())) return false;
    const FormatInfo& f = a.texture->info();
    const auto [W, H] = windowOf(pass);
    if (to.samples() != 1 || to.info().format != f.format || to.compressed() || to.staging() != nullptr || level >= to.levels()) return false;
    const TextureLevel L = to.level(level);
    if (L.width != W || L.height != H) return false;
    const uint64_t base = to.levelAddress(level);
    const uint64_t start = base - to.buffer()->gpuAddress();
    return L.pitch >= uint64_t(alignUp(W, kGmemAlignW)) * f.bytesPerPixel && L.pitch % 64 == 0 &&
           start + uint64_t(alignUp(H, kGmemAlignH)) * L.pitch <= to.buffer()->length();
}

bool gmemPlan(const RenderPass& pass, GmemPlan* plan, std::string* why, uint32_t likely, bool msaa) {
    likely |= 1u;   // (attachment 0: every pass draws into it)
    if (pass.color0 == nullptr || pass.depth != nullptr || pass.stencil != nullptr) {
        return refuse(why, "a pass without colour attachment 0, or with depth or stencil: sysmem");
    }
    const auto [W, H] = windowOf(pass);
    if (W == 0 || H == 0 || W > 0x3fff || H > 0x3fff) return refuse(why, "an empty or oversized window");
    uint32_t bytes = 0;   // a pixel's, every attachment's together
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture == nullptr) continue;
        const Texture& t = *a.texture;
        const FormatInfo& f = t.info();
        auto which = [&]() { return "colour attachment " + n(i) + " (" + f.name + " " + n(t.width()) + "x" + n(t.height()) + ")"; };   // (built only for a refusal)
        // (the formats the phone's GMEM test draws; another size or class is left in sysmem until one does)
        if ((t.samples() != 1 && (!msaa || t.compressed())) || f.depth || f.twoPlane || f.blockW != 1 || f.blockH != 1 || f.pvrtcBpp != 0 ||
            (f.bytesPerPixel != 4 && f.bytesPerPixel != 8) || f.element != kElemFloat) {
            return refuse(why, which() + ": GMEM takes 4- and 8-byte float formats, single-sampled (or linear multisample with metal_msaa)");
        }
        if (a.level >= t.levels()) return refuse(why, which() + ": no such level");
        // (a compressed one is loaded and stored by the same event blit, told the UBWC layout: encodeGmem)
        const TextureLevel L = t.level(a.level);
        if (L.width != W || L.height != H) return refuse(why, which() + ": not the window's size, " + n(W) + "x" + n(H));
        // The event blit moves whole 16 x 4 granules: past the right edge it reads and writes the row's padding, past
        // the bottom the rows after the last (turnip: tu_attachment_store_unaligned, "x2/y2 can be unaligned if equal
        // to the size of the image, since it will write into padding space"). What it stores there is what it
        // loaded, but both must lie inside the texture's buffer.
        const uint64_t start = t.memoryOffset() + L.offset + (a.slice != 0 ? uint64_t(a.slice) * t.sliceBytes() : 0);   // (in the buffer: no address asked, a memoryless texture has none yet)
        if (L.pitch < uint64_t(alignUp(W, kGmemAlignW)) * f.bytesPerPixel * t.samples() || L.pitch % 64 != 0 ||
            start + uint64_t(alignUp(H, kGmemAlignH)) * L.pitch > t.backingBytes()) {
            return refuse(why, which() + ": rows without room for the event blit's granules past the edge");
        }
        if ((likely >> i) & 1) bytes += f.bytesPerPixel * t.samples();   // (a multisample pixel's samples all live in its bin)
    }
    // GMEM below the colour cache in shares by bytes a pixel, each 16 KiB aligned (bins of whole 32 x 16 granules fit
    // their share whatever the bins' shape), among the likely attachments; an unlikely one has none (its base 0, inside
    // the bins: a stray write there would show, not hang the colour cache above them)
    GmemPlan p;
    uint32_t before = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture == nullptr) continue;
        p.bpp[i] = a.texture->info().bytesPerPixel * a.texture->samples();
        if (((likely >> i) & 1) == 0) {
            p.unplanned |= 1u << i;
            continue;
        }
        p.base[i] = uint32_t(uint64_t(kGmemCcuColorOffset) * before / bytes) & ~0x3fffu;
        before += p.bpp[i];
        p.room[i] = (uint32_t(uint64_t(kGmemCcuColorOffset) * before / bytes) & ~0x3fffu) - p.base[i];
    }
    const uint32_t whole[4] = {0, 0, W - 1, H - 1};
    if (!gmemTiles(&p, whole)) return refuse(why, "a bin too wide for GMEM");
    *plan = p;
    return true;
}

bool gmemTiles(GmemPlan* plan, const uint32_t area[4]) {
    GmemPlan p = *plan;
    p.x0 = area[0] & ~(kTileAlignW - 1);
    p.y0 = area[1] & ~(kTileAlignH - 1);
    const uint32_t w = area[2] + 1 - p.x0, h = area[3] + 1 - p.y0;
    // The bin width is fixed once a plan has one: a framebuffer fetch's descriptor holds it as its pitch (encodeInPass,
    // written before the area was known), and a tile laid out narrower read through it as sheared rows (the screen in
    // stripes over two tile columns). Only the grid's corner, the columns, the rows and the bin height follow the area.
    auto fitFor = [&](uint32_t binW) -> uint32_t {
        uint32_t fit = kTileMaxH;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            if (p.bpp[i] != 0 && ((p.unplanned >> i) & 1) == 0) fit = std::min(fit, p.room[i] / (binW * p.bpp[i]) / kTileAlignH * kTileAlignH);
        }
        return fit;
    };
    if (p.binW == 0) {
        const uint32_t minCols = divUp(alignUp(w, kTileAlignW), kTileMaxW);
        if (!gmemColsOptOn()) {
            p.cols = minCols;
            p.binW = alignUp(divUp(w, p.cols), kTileAlignW);
            const uint32_t fit = fitFor(p.binW);
            if (fit < kTileAlignH) return false;
            p.rows = divUp(h, fit);
            p.binH = alignUp(divUp(h, p.rows), kTileAlignH);
        } else {
            uint64_t bestTiles = ~uint64_t(0);
            uint32_t bestCols = 0, bestBinW = 0, bestRows = 0;
            // Prefer bins at least 256 px wide to avoid narrow vertical strips that hurt cache/VSC locality;
            // fall back to narrower widths only if no >=256 px bin fits in GMEM.
            auto search = [&](uint32_t minBw) {
                uint32_t lastBw = 0;
                const uint32_t maxCols = std::min(divUp(w, kTileAlignW), 1023u);
                for (uint32_t c = minCols; c <= maxCols; c++) {
                    const uint32_t bw = alignUp(divUp(w, c), kTileAlignW);
                    if (bw > kTileMaxW || bw < minBw || bw == lastBw) continue;
                    lastBw = bw;
                    const uint32_t ac = divUp(w, bw);
                    const uint32_t fit = fitFor(bw);
                    if (fit < kTileAlignH) continue;
                    const uint32_t rows = divUp(h, fit);
                    if (ac > 1023 || rows > 1023) continue;
                    const uint64_t tiles = uint64_t(ac) * rows;
                    if (tiles < bestTiles) {
                        bestTiles = tiles;
                        bestCols = ac;
                        bestBinW = bw;
                        bestRows = rows;
                    }
                }
            };
            search(256);
            if (bestTiles == ~uint64_t(0)) search(kTileAlignW);
            if (bestTiles == ~uint64_t(0)) return false;
            p.cols = bestCols;
            p.binW = bestBinW;
            p.rows = bestRows;
            p.binH = alignUp(divUp(h, bestRows), kTileAlignH);
        }
    } else {
        p.cols = divUp(w, p.binW);
        const uint32_t fit = fitFor(p.binW);
        if (fit < kTileAlignH) return false;
        p.rows = divUp(h, fit);
        p.binH = alignUp(divUp(h, p.rows), kTileAlignH);
    }
    for (uint32_t k = 0; k < 4; k++) p.area[k] = area[k];
    *plan = p;
    return true;
}

bool gmemAlignToBins(GmemPlan* plan) {
    GmemPlan p = *plan;
    if (p.binW == 0 || p.binH == 0) return false;
    p.x0 = p.area[0] / p.binW * p.binW;
    p.y0 = p.area[1] / p.binH * p.binH;
    p.cols = divUp(p.area[2] + 1 - p.x0, p.binW);
    p.rows = divUp(p.area[3] + 1 - p.y0, p.binH);
    const uint32_t gcols = p.x0 / p.binW + p.cols, grows = p.y0 / p.binH + p.rows;
    if (gcols > 1023 || grows > 1023) return false;   // (VSC_BIN_COUNT's and VSC_PIPE_CONFIG's 10-bit X/Y)
    *plan = p;
    return true;
}

bool gmemShare(GmemPlan* plan, uint32_t touched) {
    const uint32_t top = kGmemCcuColorOffset & ~0x3fffu;
    bool changed = false;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (plan->bpp[i] == 0) continue;
        // (an unplanned one is untouched: a draw that needed it ended the pass before it, CommandBuffer::draw)
        if (((touched >> i) & 1) == 0 || ((plan->unplanned >> i) & 1) != 0) {
            plan->bpp[i] = 0;
            plan->room[i] = 0;
            changed = true;
            continue;
        }
        // (up to the next touched attachment's bin: the bases rise with the index, gmemPlan's shares in order)
        uint32_t end = top;
        for (uint32_t j = i + 1; j < kMaxColorOutputs; j++) {
            if (plan->bpp[j] != 0 && ((touched >> j) & 1) != 0 && ((plan->unplanned >> j) & 1) == 0) {
                end = plan->base[j];
                break;
            }
        }
        if (end - plan->base[i] != plan->room[i]) changed = true;
        plan->room[i] = end - plan->base[i];
    }
    return changed;
}

uint64_t tuneKeyOf(const RenderPass& pass) {
    uint64_t k = 0xcbf29ce484222325ull;   // FNV-1a over the window and each attachment's format
    auto mix = [&](uint64_t v) {
        for (int i = 0; i < 8; i++) k = (k ^ ((v >> (8 * i)) & 0xff)) * 0x100000001b3ull;
    };
    const auto [W, H] = windowOf(pass);
    mix(uint64_t(W) << 32 | H);
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        mix(a.texture != nullptr ? uint64_t(a.texture->format()) + 1 : 0);
    }
    return k | 1;   // (never 0, which says "not tuned")
}

bool gmemClearWords(const FormatInfo& f, const double rgba[4], uint32_t out[4]) {
    out[0] = out[1] = out[2] = out[3] = 0;
    for (int c = 0; c < 4; c++) {
        if (!finite(rgba[c])) return false;
    }
    if (f.fmt6 == FMT6_8_8_8_8_UNORM && f.bytesPerPixel == 4 && f.element == kElemFloat) {
        for (int c = 0; c < 4; c++) {
            const double v = f.srgb && c < 3 ? linearToSrgb(float(rgba[c])) : rgba[c];
            out[0] |= unorm8Of(float(v)) << (8 * c);
        }
        return true;
    }
    if (f.fmt6 == FMT6_16_16_16_16_FLOAT && f.bytesPerPixel == 8) {
        out[0] = halfOf(float(rgba[0])) | halfOf(float(rgba[1])) << 16;
        out[1] = halfOf(float(rgba[2])) | halfOf(float(rgba[3])) << 16;
        return true;
    }
    return false;
}

bool drawArea(const RenderPass& pass, const Draw& draw, uint32_t area[4]) {
    const auto [W, H] = windowOf(pass);
    const Viewport& vp = draw.viewport;
    if (!finite(vp.x) || !finite(vp.y) || !finite(vp.width) || !finite(vp.height) || !(vp.width > 0.0) || !(vp.height > 0.0) || vp.x >= double(W) ||
        vp.y >= double(H) || vp.x + vp.width <= 0.0 || vp.y + vp.height <= 0.0) {
        return false;
    }
    uint32_t x0 = uint32_t(std::max(0.0, std::floor(vp.x))), y0 = uint32_t(std::max(0.0, std::floor(vp.y)));
    uint32_t x1 = std::min(W, uint32_t(std::ceil(vp.x + vp.width))) - 1, y1 = std::min(H, uint32_t(std::ceil(vp.y + vp.height))) - 1;
    const Scissor& sc = draw.scissor;
    if (sc.width != 0) {
        if (sc.height == 0 || uint64_t(sc.x) + sc.width > W || uint64_t(sc.y) + sc.height > H) return false;
        x0 = std::max(x0, sc.x);
        y0 = std::max(y0, sc.y);
        x1 = std::min(x1, sc.x + sc.width - 1);
        y1 = std::min(y1, sc.y + sc.height - 1);
    }
    if (x0 > x1 || y0 > y1) return false;
    area[0] = x0, area[1] = y0, area[2] = x1, area[3] = y1;
    return true;
}

uint32_t gmemNeeds(const Program& program, const RenderPass& pass) {
    uint32_t mask = drawnAttachments(program, pass);
    for (uint32_t i = 0; i < kMaxTextureSlots && i < program.fs.k.numTextureSlots; i++) {
        if (program.fs.k.textures[i].fbTarget != 0) mask |= 1u << (program.fs.k.textures[i].fbTarget - 1u);
    }
    return mask;
}

uint32_t drawnAttachments(const Program& program, const RenderPass& pass) {
    uint32_t mask = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs && i < program.fs.numColorOutputs; i++) {
        if (i == 1 && program.fs.dualSrcBlend) continue;   // (the blend's second source, not attachment 1)
        const ColorBlend& cb = i == 0 ? program.blend : program.moreBlend[i - 1];
        if (program.fs.colorRegid[i] != kRegidNone && attachmentOf(pass, i).texture != nullptr && (cb.writeMask & 0xf) != 0) mask |= 1u << i;
    }
    return mask;
}

bool gmemDrawOk(const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings, const Bindings& fsBindings, std::string* why) {
    if (pass.color0 != nullptr && pass.color0->samples() > 1) {
        // (a framebuffer fetch reads the bin as a texture of one sample a pixel; a multisample bin is not one)
        for (uint32_t i = 0; i < kMaxTextureSlots && i < program.fs.k.numTextureSlots; i++) {
            if (program.fs.k.textures[i].fbTarget != 0) return refuse(why, "a framebuffer fetch of a multisample attachment");
        }
    }
    if ((program.vs.k.numSsbos != 0 && (program.ssboWrites & 1)) || (program.fs.k.numSsbos != 0 && (program.ssboWrites & 2))) {
        return refuse(why, "a stage that writes its device buffers: replayed per tile it would write them per tile");
    }
    for (const Stage* s : {&program.vs, &program.fs}) {
        for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
            if (s->k.textures[i].kind == kTexImage) return refuse(why, "a stage that writes a texture");
        }
    }
    if (draw.visibilityMode != 0) return refuse(why, "a visibility result: the tiles would count each sample once a tile");
    for (const Bindings* b : {&vsBindings, &fsBindings}) {
        for (const Texture* t : b->textures) {
            // (a draw sampling what the pass draws into reads memory, which in GMEM holds the target as it was before the pass)
            for (uint32_t i = 0; t != nullptr && i < kMaxColorOutputs; i++) {
                if (attachmentOf(pass, i).texture != nullptr && t->memoryKey() == attachmentOf(pass, i).texture->memoryKey()) {
                    return refuse(why, "a texture over colour attachment " + n(i) + "'s memory");
                }
            }
        }
    }
    return true;
}

void encodeGmem(pm4::Stream& stream, const RenderPass& pass, const GmemPlan& plan, const std::vector<std::pair<uint64_t, uint32_t>>& bodies,
                uint64_t table, const Options& o, uint32_t load, uint32_t store, bool fetch, uint32_t clear, const uint32_t (*clearWords)[4], uint64_t vscArg, const BinTiming* timing,
                const TileResolve* resolve) {
    const auto [W, H] = windowOf(pass);
    // a plan whose corner is not on the window's bin grid cannot be binned (the caller's bug): drawn without, every draw in every tile
    const bool aligned = plan.binW != 0 && plan.binH != 0 && plan.x0 % plan.binW == 0 && plan.y0 % plan.binH == 0;
    const uint64_t vsc = aligned ? vscArg : 0;
    // the colour cache out of the tiles' way (it is not pipelined: after a WFI, as the sysmem value is written)
    stream.waitForIdle();
    reg(stream, REG_A6XX_RB_CCU_CNTL, rbCcuCntlGmem());
    // the event blit's state common to every load and store (event_blit_setup): over the render area in granules
    // (tu6_emit_blit_scissor with align), single-sampled
    const uint32_t bx1 = std::min(alignUp(plan.area[2] + 1, kGmemAlignW), alignUp(W, kGmemAlignW)) - 1;
    const uint32_t by1 = std::min(alignUp(plan.area[3] + 1, kGmemAlignH), alignUp(H, kGmemAlignH)) - 1;
    regs(stream, REG_A6XX_RB_BLIT_SCISSOR_TL, {regXY(plan.area[0] & ~(kGmemAlignW - 1), plan.area[1] & ~(kGmemAlignH - 1)), regXY(bx1, by1)});
    // (the bins' sample count, which the draws' state wrote too: turnip's event_blit_setup writes it from the attachment, tu_emit_blit
    // before each blit; 0 for a pass of one sample)
    const uint32_t passSamples = pass.color0 != nullptr ? pass.color0->samples() : 1;
    const a3xx_msaa_samples gmemSamples = passSamples == 4 ? MSAA_FOUR : passSamples == 2 ? MSAA_TWO : MSAA_ONE;
    reg(stream, REG_A6XX_RB_BLIT_GMEM_MSAA_CNTL, A6XX_RB_BLIT_GMEM_MSAA_CNTL_SAMPLES(gmemSamples));
    reg(stream, REG_A6XX_RB_UNKNOWN_88D0, 0);
    // one attachment's load or store (event_blit_run): its memory as the destination, its bin where RB_MRT's BASE_GMEM
    // puts it (plan.base, which the draws were given)
    auto blitTo = [&](pm4::Stream& stream, uint32_t i, a6xx_blit_event_type type) {
        const Attachment a = attachmentOf(pass, i);
        const Texture& t = *a.texture;
        const FormatInfo& f = t.info();
        const uint64_t base = t.levelAddress(a.level) + (a.slice != 0 ? uint64_t(a.slice) * t.sliceBytes() : 0);
        if (t.compressed()) {
            // A UBWC attachment: the destination as fdl6_view_init gives it for a blit (RB_BLIT_DST_INFO: TILE6_3, the
            // tiled layout's WZYX, FLAGS) and its flag buffer in RB_BLIT_FLAG_DST, the address and FLAG_BUFFER_PITCH's
            // pitch and layer -- turnip's event_blit_run (tu_clear_blit.cc:1990-1995) for the load and the store alike.
            // The store compresses the bin's granules into memory, the load decompresses them into the bin.
            regs(stream, REG_A6XX_RB_BLIT_DST_INFO, {rbBlitDstInfo(colorFmt(f), TILE6_3, WZYX, gmemSamples) | A6XX_RB_BLIT_DST_INFO_FLAGS, uint32_t(base), uint32_t(base >> 32),
                                                     uint32_t(t.level(a.level).pitch) >> 6});
            regs(stream, REG_A6XX_RB_BLIT_FLAG_DST, {uint32_t(t.flagAddress()), uint32_t(t.flagAddress() >> 32),
                                                     A6XX_RB_BLIT_FLAG_DST_PITCH_PITCH(t.flagPitch()) | A6XX_RB_BLIT_FLAG_DST_PITCH_ARRAY_PITCH(t.flagLayerSize() >> 2)});
        } else {
            regs(stream, REG_A6XX_RB_BLIT_DST_INFO,
                 {rbBlitDstInfo(colorFmt(f), TILE6_LINEAR, f.swap, gmemSamples), uint32_t(base), uint32_t(base >> 32), uint32_t(t.level(a.level).pitch) >> 6});
            regs(stream, REG_A6XX_RB_BLIT_FLAG_DST, {0, 0, 0});
        }
        reg(stream, REG_A6XX_RB_BLIT_BASE_GMEM, plan.base[i]);
        reg(stream, REG_A6XX_RB_BLIT_INFO, rbBlitInfo(type, false));
        event(stream, BLIT);
    };
    // The multisample attachment's tile resolved into its single-sampled texture as it leaves GMEM (turnip's tu_emit_blit through
    // tu_store_gmem_attachment with blit_can_resolve): the same store event, the bin read under RB_BLIT_GMEM_MSAA_CNTL's count,
    // the destination one sample (RB_BLIT_DST_INFO.SAMPLES 1) so the RB averages them -- "integer" formats take sample 0
    auto resolveTo = [&](pm4::Stream& stream, uint32_t i) {
        const Texture& to = *resolve->to[i];
        const FormatInfo& f = to.info();
        const uint64_t base = to.levelAddress(resolve->level[i]);
        regs(stream, REG_A6XX_RB_BLIT_DST_INFO,
             {rbBlitDstInfo(colorFmt(f), TILE6_LINEAR, f.swap, MSAA_ONE), uint32_t(base), uint32_t(base >> 32), uint32_t(to.level(resolve->level[i]).pitch) >> 6});
        regs(stream, REG_A6XX_RB_BLIT_FLAG_DST, {0, 0, 0});
        reg(stream, REG_A6XX_RB_BLIT_BASE_GMEM, plan.base[i]);
        reg(stream, REG_A6XX_RB_BLIT_INFO, rbBlitInfo(BLIT_EVENT_STORE, f.element != kElemFloat));
        event(stream, BLIT);
    };
    const uint32_t resolveMask = resolve != nullptr ? resolve->mask : 0u;
    auto blit = [&](uint32_t i, a6xx_blit_event_type type) { blitTo(stream, i, type); };
    const uint32_t bin = binControlGmem(o.binControlLrzFeedback, plan.binW, plan.binH);
    // The pipes: as fd's gmem layout groups bins (freedreno_gmem.c: tpp_y up by 2 until the rows fit the pipes, then
    // tpp_x up by 1), and each tile's place in its pipe the order the tiles are drawn in
    // the VSC's grid is the window's, from its corner (6d7ddb06): the plan's tiles are bins (bx0 + tx, by0 + ty) of it
    const uint32_t bx0 = vsc != 0 ? plan.x0 / plan.binW : 0, by0 = vsc != 0 ? plan.y0 / plan.binH : 0;
    const uint32_t gcols = bx0 + plan.cols, grows = by0 + plan.rows;
    uint32_t tppX = 1, tppY = 1;
    while (divUp(grows, tppY) > kNumVscPipes) tppY += 2;
    while (divUp(grows, tppY) * divUp(gcols, tppX) > kNumVscPipes) tppX++;
    const uint32_t pipesX = divUp(gcols, tppX);
    const uint64_t drawStrm = vsc, drawSizes = vsc + uint64_t(kNumVscPipes) * kVscDrawPitch, primStrm = drawSizes + kVscSizesBytes;
    auto crumb = [&](uint32_t v) {
        if (o.gmemBinningTrace && vsc != 0) stream.memWrite(drawSizes + kVscTraceAt, &v, 1);
    };
    crumb(0xa);
    if (vsc != 0) {
        // the binning pass (emit_binning_pass): the whole window, RM6_BIN_VISIBILITY, the bins' layout, every draw once
        regs(stream, REG_A6XX_GRAS_SC_WINDOW_SCISSOR_TL, {regXY(plan.x0, plan.y0), regXY(plan.x0 + plan.cols * plan.binW - 1, plan.y0 + plan.rows * plan.binH - 1)});
        command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_VISIBILITY));
        command1(stream, CP_SET_VISIBILITY_OVERRIDE, 1);
        command1(stream, CP_SET_MODE, 1);
        stream.waitForIdle();
        reg(stream, REG_A6XX_VFD_MODE_CNTL, A6XX_VFD_MODE_CNTL_RENDER_MODE(BINNING_PASS));
        const uint32_t binning = binControl(BINNING_PASS, BUFFERS_IN_GMEM, o.binControlLrzFeedback ? LRZ_FEEDBACK_EARLY_LRZ_LATE_Z : LRZ_FEEDBACK_NONE,
                                            plan.binW, plan.binH) | (o.binControlLrzFeedback ? 0u : A6XX_GRAS_BIN_CONTROL_FORCE_LRZ_WRITE_DIS);
        reg(stream, REG_A6XX_GRAS_BIN_CONTROL, binning);
        reg(stream, REG_A6XX_RB_BIN_CONTROL, binning);
        reg(stream, REG_A6XX_RB_BIN_CONTROL2, A6XX_RB_BIN_CONTROL2_BINW(plan.binW) | A6XX_RB_BIN_CONTROL2_BINH(plan.binH));
        reg(stream, REG_A6XX_VSC_BIN_SIZE, vscBinSize(plan.binW, plan.binH));
        reg64(stream, REG_A6XX_VSC_DRAW_STRM_SIZE_ADDRESS, drawSizes);
        reg(stream, REG_A6XX_VSC_BIN_COUNT, vscBinCount(gcols, grows));
        {
            uint32_t pipes[kNumVscPipes] = {};
            uint32_t p = 0;
            for (uint32_t y = 0; y < grows; y += tppY) {
                for (uint32_t x = 0; x < gcols; x += tppX) {
                    pipes[p++] = vscPipeConfig(x, y, std::min(tppX, gcols - x), std::min(tppY, grows - y));
                }
            }
            stream.registers(REG_A6XX_VSC_PIPE_CONFIG_REG, pipes, kNumVscPipes);
        }
        regs(stream, REG_A6XX_VSC_PRIM_STRM_ADDRESS, {uint32_t(primStrm), uint32_t(primStrm >> 32), kVscPrimPitch, kVscPrimPitch - 64});
        regs(stream, REG_A6XX_VSC_DRAW_STRM_ADDRESS, {uint32_t(drawStrm), uint32_t(drawStrm >> 32), kVscDrawPitch, kVscDrawPitch - 64});
        reg(stream, REG_A6XX_PC_POWER_CNTL, kMagicPcPowerCntl);
        reg(stream, REG_A6XX_VFD_POWER_CNTL, kMagicPcPowerCntl);
        event(stream, UNK_2C);
        reg(stream, REG_A6XX_RB_WINDOW_OFFSET, regXY(0, 0));
        reg(stream, REG_A6XX_SP_TP_WINDOW_OFFSET, regXY(0, 0));
        if (o.gmemBinningStage != 1) {
            for (const auto& [at, words] : bodies) stream.indirect(at, words);
        }
        event(stream, UNK_2D);
        // the VSC wrote through the UCHE and the command processor reads the streams uncached: flushed and waited for
        stream.waitForIdle();
        eventTimestamp(stream, CACHE_FLUSH_TS, table + kTableBinFlushAt, kBinFlushValue, false);
        waitForWord(stream, table + kTableBinFlushAt, kBinFlushValue);
        stream.waitForMe();
        crumb(1);
        // A stream past its pipe's limit is cut short and its tiles would miss draws: the command processor compares each
        // used pipe's sizes with the limits (turnip's emit_vsc_overflow_test) and marks the queue's word, which turns the
        // binning off from then on (CommandBuffer::finish) -- this frame is what it is, the next ones draw every draw
        {
            uint32_t used = 0;
            for (uint32_t y = 0; y < grows; y += tppY) used += divUp(gcols, tppX);
            const uint64_t flag = drawSizes + kVscOverflowAt;
            for (uint32_t p = 0; p < used; p++) {
                for (uint32_t k = 0; k < 2; k++) {
                    const uint32_t limit = k == 0 ? kVscDrawPitch - 64 : kVscPrimPitch - 64;
                    const uint32_t w[8] = {uint32_t(WRITE_GE) | 1u << 8, (k == 0 ? 0x0c78u : 0x0c58u) + p, 0, limit, ~0u, uint32_t(flag), uint32_t(flag >> 32), 1u + k};
                    stream.packet(CP_COND_WRITE5, w, 8);
                }
            }
            stream.packet(CP_WAIT_MEM_WRITES, nullptr, 0);
        }
        // (and what the VSC says it wrote: VSC_STATE, VSC_PRIM_STRM_SIZE and VSC_DRAW_STRM_SIZE, 32 pipes each, after the word)
        for (uint32_t k = 0; o.gmemBinningTrace && k < 3; k++) {
            const uint64_t at = drawSizes + kVscTraceAt + 0x80 * (k + 1);
            const uint32_t w[3] = {(0x0c38u + 0x20u * k) | 32u << CP_REG_TO_MEM_0_CNT__SHIFT, uint32_t(at), uint32_t(at >> 32)};
            stream.packet(CP_REG_TO_MEM, w, 3);
        }
    }
    for (uint32_t ry = 0; ry < plan.rows; ry++) {
        for (uint32_t rx = 0; rx < plan.cols; rx++) {
            const bool reverse = o.gmemBinningStage == 8;   // (the bisect's: the tiles last to first)
            const uint32_t ty = reverse ? plan.rows - 1 - ry : ry, tx = reverse ? plan.cols - 1 - rx : rx;
            const uint32_t x1 = plan.x0 + tx * plan.binW, y1 = plan.y0 + ty * plan.binH;
            const uint32_t x2 = x1 + plan.binW - 1, y2 = y1 + plan.binH - 1;
            // tu6_emit_tile_select without a binning pass: every draw visits every tile, the window scissor keeping
            // what it writes inside this one; the window offset makes the tile's corner GMEM's origin. The window is
            // the whole bin even past the target's edge, as turnip's is: the draws' own scissors stop at the edge, and
            // the event blit's granules there are in the bin
            command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_RENDER_START) | A6XX_CP_SET_MARKER_0_USES_GMEM);
            reg(stream, REG_A6XX_GRAS_BIN_CONTROL, bin);
            reg(stream, REG_A6XX_RB_BIN_CONTROL, bin);
            reg(stream, REG_A6XX_RB_BIN_CONTROL2, A6XX_RB_BIN_CONTROL2_BINW(plan.binW) | A6XX_RB_BIN_CONTROL2_BINH(plan.binH));
            reg(stream, REG_A6XX_VFD_MODE_CNTL, A6XX_VFD_MODE_CNTL_RENDER_MODE(RENDERING_PASS));
            regs(stream, REG_A6XX_GRAS_SC_WINDOW_SCISSOR_TL, {regXY(x1, y1), regXY(x2, y2)});
            regs(stream, REG_A6XX_GRAS_2D_RESOLVE_CNTL_1, {regXY(x1, y1), regXY(x2, y2)});
            reg(stream, REG_A6XX_RB_WINDOW_OFFSET, regXY(x1, y1));
            reg(stream, REG_A6XX_RB_WINDOW_OFFSET2, regXY(x1, y1));
            reg(stream, REG_A6XX_SP_WINDOW_OFFSET, regXY(x1, y1));
            reg(stream, REG_A6XX_SP_TP_WINDOW_OFFSET, regXY(x1, y1));
            const bool streams = vsc != 0 && (o.gmemBinningStage == 0 || o.gmemBinningStage >= 3);
            uint32_t vscPipe = 0, vscBit = 0;   // (this tile's place in the VSC_STATE bitmaps, for gmemSkipEmpty)
            if (streams) {
                // this tile's streams: its pipe's, and its place in the pipe (fd6_emit_tile_prep)
                const uint32_t gx = bx0 + tx, gy = by0 + ty;
                const uint32_t pipe = (gy / tppY) * pipesX + gx / tppX;
                const uint32_t px = (gx / tppX) * tppX, py = (gy / tppY) * tppY;
                const uint32_t pw = std::min(tppX, gcols - px), ph = std::min(tppY, grows - py);
                const uint32_t n = (gy - py) * pw + (gx - px);
                vscPipe = pipe;
                vscBit = n;
                crumb(0x100 + ty * plan.cols + tx);
                stream.waitForMe();
                command1(stream, CP_SET_MODE, 0);
                // (by offsets from the VSC registers the binning pass set, as turnip on A6XX; fd6's CP_SET_BIN_DATA5 with the
                // addresses works as well, stage 7, once RM6_BIN_END_OF_DRAWS lets each tile's streams go)
                const uint32_t w[4] = {cpSetBinData5_0(pw * ph, n), pipe * kVscDrawPitch, pipe * 4, pipe * kVscPrimPitch};
                if (o.gmemBinningStage == 7) {
                    const uint64_t d = drawStrm + uint64_t(pipe) * kVscDrawPitch, z = drawSizes + pipe * 4ull, q = primStrm + uint64_t(pipe) * kVscPrimPitch;
                    const uint32_t a[7] = {w[0], uint32_t(d), uint32_t(d >> 32), uint32_t(z), uint32_t(z >> 32), uint32_t(q), uint32_t(q >> 32)};
                    stream.packet(CP_SET_BIN_DATA5, a, 7);
                } else if (o.gmemBinningStage != 6) {
                    stream.packet(CP_SET_BIN_DATA5_OFFSET, w, 4);
                }
                command1(stream, CP_SET_VISIBILITY_OVERRIDE, o.gmemBinningStage == 5 ? 1 : 0);
                if (o.gmemBinningStage != 4) command1(stream, CP_SKIP_IB2_ENABLE_GLOBAL, 1);   // (fd6_emit_tile_prep's, with a binning pass)
                crumb(0x200 + ty * plan.cols + tx);
            } else {
                command1(stream, CP_SET_VISIBILITY_OVERRIDE, 1);
                command1(stream, CP_SET_MODE, 0);
            }
            // gmemSkipEmpty (fd6_gmem.c's emit_conditional_ib): the loads of what the tile does not clear, and the stores of the same, run only
            // where the binning pass found a primitive in this bin: VSC_STATE_REG(pipe) bit n, tested by CP_REG_TEST and CP_COND_REG_EXEC
            // PRED_TEST over the blits' words. A bin without one is drawn into by nothing (every draw is USE_VISIBILITY), so what the load and
            // the store would carry is memory's own; a cleared attachment is stored in every bin, and an unbinned pass or one on a corner's
            // grid (gmemBinning=2) keeps all its blits
            // (nor a pass whose tiles resolve an attachment they do not clear: a bin no primitive reaches still holds what it loaded, which
            // the resolve texture has never had -- skipped, its pixels there would stay as they were)
            const bool skipEmpty = o.gmemSkipEmpty && streams && o.gmemBinningStage == 0 && plan.x0 == 0 && plan.y0 == 0 && (resolveMask & ~clear) == 0;
            // (the predicate, then its group's words behind a count)
            auto conditional = [&](const pm4::Stream& group) {
                if (group.size() == 0) return;
                const uint32_t t[1] = {(REG_A6XX_VSC_STATE_REG + vscPipe) | vscBit << CP_REG_TEST_0_BIT__SHIFT | CP_REG_TEST_0_WAIT_FOR_ME};
                stream.packet(CP_REG_TEST, t, 1);
                const uint32_t c[2] = {uint32_t(CP_COND_REG_EXEC_PRED_TEST) << CP_COND_REG_EXEC_0_MODE__SHIFT, uint32_t(group.size())};
                stream.packet(CP_COND_REG_EXEC, c, 2);
                stream.append(group.words().data(), group.size());
            };
            if (skipEmpty) {
                pm4::Stream group;
                for (uint32_t i = 0; o.gmemLoad && i < kMaxColorOutputs; i++) {
                    if ((load >> i) & 1) blitTo(group, i, BLIT_EVENT_LOAD);
                }
                conditional(group);
            } else {
                for (uint32_t i = 0; o.gmemLoad && i < kMaxColorOutputs; i++) {
                    if ((load >> i) & 1) blit(i, BLIT_EVENT_LOAD);
                }
            }
            // a Clear in the tile (clear_gmem_attachment): the base format, the colour, all four components
            for (uint32_t i = 0; clearWords != nullptr && i < kMaxColorOutputs; i++) {
                if (!((clear >> i) & 1)) continue;
                reg(stream, REG_A6XX_RB_BLIT_DST_INFO, rbBlitDstInfo(colorFmt(attachmentOf(pass, i).texture->info()), TILE6_LINEAR, WZYX));
                reg(stream, REG_A6XX_RB_BLIT_INFO, rbBlitInfo(BLIT_EVENT_CLEAR, false, 0xf));
                reg(stream, REG_A6XX_RB_BLIT_BASE_GMEM, plan.base[i]);
                reg(stream, REG_A6XX_RB_UNKNOWN_88D0, 0);
                regs(stream, REG_A6XX_RB_BLIT_CLEAR_COLOR_DW0, {clearWords[i][0], clearWords[i][1], clearWords[i][2], clearWords[i][3]});
                event(stream, BLIT);
            }
            // A framebuffer fetch reads GMEM through the texture caches, which still hold what the last tile's fetches
            // read at the same GMEM addresses (probe "GMEM: framebuffer fetch": 9221 pixels of 24 tiles from the tile
            // before): dropped once a tile, the loads waited for first
            // (and, under gmemCondDraws, both the invalidation and the draws behind the tile's bit, as the conditional loads and stores are: where no
            // primitive reaches the bin nothing of the draws can, and a fetch has nothing to read -- origin/gpu-redwood 8aa0667c measured the Control
            // Center's glass passes, a few draws over 56 tiles of which most stay empty: 0.59 -> 0.50 ms, the GPU 15.56 -> 15.27 ms a frame.
            // Boot-arg metal_conddraws=0: every tile runs them, as before. The timed tile's stamps are inside the predicate too)
            const bool condDraws = skipEmpty && o.gmemCondDraws;
            pm4::Stream drawn;
            pm4::Stream& into = condDraws ? drawn : stream;
            if (fetch) {
                into.waitForIdle();
                event(into, CACHE_INVALIDATE);
            }
            // (an IB2: the draws' words once in memory, not once a tile in the stream; IB2s, past what one IB_SIZE counts)
            if (timing != nullptr && timing->tile == ty * plan.cols + tx) {
                // the timed tile: each draw alone between two stamps of the always-on counter (CP_ALWAYS_ON_COUNTER)
                auto stamp = [&](uint32_t slot) {
                    const uint64_t at = timing->stamps + 8ull * slot;
                    into.waitForIdle();
                    const uint32_t w[3] = {CP_REG_TO_MEM_0_REG(0x0980) | CP_REG_TO_MEM_0_CNT(2) | CP_REG_TO_MEM_0_64B, uint32_t(at), uint32_t(at >> 32)};
                    into.packet(CP_REG_TO_MEM, w, 3);
                };
                for (const auto& [at, words] : timing->prefix) into.indirect(at, words);
                for (const BinTiming::Interval& d : timing->draws) {
                    stamp(uint32_t(2 * d.slot));
                    for (const auto& [at, words] : d.runs) into.indirect(at, words);
                    stamp(uint32_t(2 * d.slot + 1));
                }
            } else {
                for (const auto& [at, words] : bodies) into.indirect(at, words);
            }
            if (condDraws) conditional(drawn);
            crumb(0x300 + ty * plan.cols + tx);
            // The command processor queues each tile's streams and lets one go only at this marker (tu6_render_tile's,
            // under hw binning): without it the third tile's CP_SET_BIN_DATA5 found the queue full and its draws hung
            // in PC, in whichever order the tiles ran (probe --bin-trace)
            if (streams && o.gmemBinningStage != 9) command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_END_OF_DRAWS) | A6XX_CP_SET_MARKER_0_USES_GMEM);
            command1(stream, CP_SKIP_IB2_ENABLE_GLOBAL, 0);
            command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_RESOLVE) | A6XX_CP_SET_MARKER_0_USES_GMEM);
            if (skipEmpty) {
                pm4::Stream group;
                for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                    if (!(((store | resolveMask) >> i) & 1)) continue;
                    pm4::Stream& into = ((clear >> i) & 1) ? stream : group;   // (a cleared one is stored everywhere)
                    if ((store >> i) & 1) blitTo(into, i, BLIT_EVENT_STORE);
                    if ((resolveMask >> i) & 1) resolveTo(into, i);
                }
                conditional(group);
            } else {
                for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                    if ((store >> i) & 1) blit(i, BLIT_EVENT_STORE);
                    if ((resolveMask >> i) & 1) resolveTo(stream, i);
                }
            }
            // (neither turnip's tile store IB nor fd6_emit_tile_gmem2mem waits for idle after the stores: the next tile's loads and the
            // end's CCU flush are ordered behind them in the pipeline; kept by default as the stores' last word, metal_gmem_tile_wfi=0)
            if (o.gmemTileWfi) stream.waitForIdle();
            command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_RENDER_END));
            crumb(0x400 + ty * plan.cols + tx);
        }
    }
    // the stores out of the blit cache (tu6_tile_render_end's FD_CCU_CLEAN_BLIT_CACHE: PC_CCU_RESOLVE_TS on A6XX), waited
    // for as the tail waits for its flushes; then the CCU back where every other pass here expects it
    eventTimestamp(stream, PC_CCU_RESOLVE_TS, table + kTableBlitFlushAt, kBlitFlushValue, false);
    waitForWord(stream, table + kTableBlitFlushAt, kBlitFlushValue);
    stream.waitForIdle();
    reg(stream, REG_A6XX_RB_CCU_CNTL, rbCcuCntlSysmem() | (o.ccuConcurrentResolve ? A6XX_RB_CCU_CNTL_CONCURRENT_RESOLVE : 0u));
    crumb(0x999);
}

bool encodeClear(pm4::Stream& stream, const RenderPass& pass, uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o) {
    if (!checkTarget(pass, why)) {
        return false;
    }
    const bool depthClear = (pass.depth != nullptr && pass.depthLoad == LoadAction::kClear) || (pass.stencil != nullptr && pass.stencilLoad == LoadAction::kClear);
    if (!anyColorClear(pass) && !depthClear) {
        return refuse(why, "a pass without a draw and with load action " + n(uint32_t(pass.load)) + ": only a Clear writes anything then");
    }
    ClearWords clears[kMaxColorOutputs];
    if (!clearsOf(pass, clears, why)) {
        return false;
    }
    tableStart(tableCpu);
    passStart(stream, windowOf(pass).first, windowOf(pass).second, table, o);
    clearAll(stream, pass, clears, table);
    zsClears(stream, pass, table);
    passTail(stream, table, o, pass.depth != nullptr);
    return true;
}

uint32_t halfBitsOf(float f) { return halfOf(f); }

bool encodeBlit(pm4::Stream& stream, const Texture& src, uint32_t srcLevel, BlitRect s, const Texture& dst, uint32_t dstLevel, BlitRect d, bool linear,
                uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o) {
    const FormatInfo &sf = src.info(), &df = dst.info();
    // (the S8 plane of a Depth32Float_Stencil8 texture, as its X32_Stencil8 view, is the one depth layout this reads: tiled TILE6_3 as a
    // plain 8-bit image, turnip's own way to copy stencil out (r2d_src with the stencil format). metal_glyphdump reads it back so)
    const bool stencilSrc = src.format() == PixelFormat::kX32Stencil8;
    if ((sf.depth && !stencilSrc) || df.depth) {
        return refuse(why, std::string("a copy of a ") + (sf.depth && !stencilSrc ? sf.name : df.name) + " texture: a depth texture is tiled, the 2D copy is written for linear ones");
    }
    // A compressed texture on either side (UBWC, read and written by the 2D engine through its flag buffer as turnip's
    // r2d_src and r2d_dst do over a UBWC view): a copy of its own format, pixel for pixel, of its one level -- or a
    // multisample attachment's resolve into one, which turnip's resolve_sysmem sends through the same r2d_dst. A scale, a
    // filter or a turn into or out of one is nothing anything here asks for, and is refused rather than sent unmeasured
    // metal_rt8: a render target of RGBA16Float or RG16Float stored as 8-bit unorm (the plug-in's experiment) and a texture of the
    // 16-bit format it answers to are copied through the engine's own conversion: the source is sampled as float, the
    // destination's format narrows or widens it (Metal never pairs these two formats otherwise: it asks for one pixel format)
    auto rt8Pair = [](const FormatInfo& x, const FormatInfo& y) {
        auto half = [](const FormatInfo& f) { return f.fmt6 == FMT6_16_16_16_16_FLOAT || f.fmt6 == FMT6_16_16_FLOAT; };
        auto narrow = [](const FormatInfo& f) { return f.fmt6 == FMT6_8_8_8_8_UNORM || f.fmt6 == FMT6_8_8_UNORM; };
        return (half(x) && narrow(y) && x.bytesPerPixel == 2 * y.bytesPerPixel) || (half(y) && narrow(x) && y.bytesPerPixel == 2 * x.bytesPerPixel);
    };
    const bool converts = sf.fmt6 != df.fmt6 && rt8Pair(sf, df);
    if ((src.compressed() || dst.compressed()) &&
        ((sf.fmt6 != df.fmt6 && !converts) || (converts && sf.swap != df.swap) || sf.swap != df.swap || srcLevel != 0 || dstLevel != 0 || linear || o.rotate2d != 0 || s.w != d.w || s.h != d.h)) {
        return refuse(why, std::string("a copy ") + (src.compressed() ? "from" : "into") + " a compressed texture: of its own format, pixel for pixel, unturned, " +
                               "from and into level 0 is what is served");
    }
    if ((sf.fmt6 != df.fmt6 && !converts) || sf.swap != df.swap) {
        return refuse(why, std::string("a copy from ") + sf.name + " to " + df.name + ": the two must be one pixel format (an sRGB pair is one)");
    }
    if (srcLevel >= src.levels() || dstLevel >= dst.levels()) {
        return refuse(why, "a copy from mip level " + n(srcLevel) + " of " + n(src.levels()) + " into level " + n(dstLevel) + " of " + n(dst.levels()));
    }
    const TextureLevel SL = src.level(srcLevel), DL = dst.level(dstLevel);
    auto inside = [](const BlitRect& r, const TextureLevel& l) { return r.w != 0 && r.h != 0 && uint64_t(r.x) + r.w <= l.width && uint64_t(r.y) + r.h <= l.height; };
    if (!inside(s, SL) || !inside(d, DL)) {
        return refuse(why, "a copy of " + n(s.w) + " x " + n(s.h) + " at (" + n(s.x) + ", " + n(s.y) + ") of a " + n(SL.width) + " x " + n(SL.height) + " level into " +
                               n(d.w) + " x " + n(d.h) + " at (" + n(d.x) + ", " + n(d.y) + ") of a " + n(DL.width) + " x " + n(DL.height) + " one: a rectangle outside its level or empty");
    }
    // a quarter turn (ROTATE_90, ROTATE_270) lays a W x H rectangle down as H x W: that is the copy's own size, not a
    // scale, and the engine is asked for nothing it has not been measured doing (the probe's rotations), so it is copied
    // pixel for pixel or refused
    if (o.rotate2d > 5) {
        return refuse(why, "a copy turned by rotation " + n(o.rotate2d) + ": a6xx_rotation has 0 to 5");
    }
    const bool quarter = o.rotate2d == 1 || o.rotate2d == 3;
    const bool scaled = quarter ? (s.w != d.h || s.h != d.w) : (s.w != d.w || s.h != d.h);
    if (o.rotate2d != 0 && (scaled || linear || src.samples() != 1)) {
        return refuse(why, "a turned copy that scales, filters or resolves: " + n(s.w) + " x " + n(s.h) + " into " + n(d.w) + " x " + n(d.h) +
                               " by rotation " + n(o.rotate2d) + " is copied pixel for pixel or not at all");
    }
    // A multisample source is a resolve (turnip's resolve_sysmem through r2d): the engine reads its SAMPLES samples a
    // pixel and, for a float or unorm format, averages them (fdl6_view_init's samples_average); an integer one takes
    // sample 0, as Metal's resolve of an integer attachment does. Nothing is written into a multisample texture here.
    if (dst.samples() != 1) {
        return refuse(why, "a copy into a multisample texture: its samples are drawn, cleared or resolved from, not copied into");
    }
    if (src.samples() != 1 && (scaled || linear)) {
        return refuse(why, "a resolve that scales or filters: a multisample source is resolved pixel for pixel");
    }
    if (linear && scaled && sf.element != kElemFloat) {
        return refuse(why, std::string("a linear scale of ") + sf.name + ": an integer format is not filtered");
    }
    if (&src == &dst && srcLevel == dstLevel && s.x < d.x + d.w && d.x < s.x + s.w && s.y < d.y + d.h && d.y < s.y + s.h) {
        return refuse(why, "a copy within one level whose two rectangles overlap: the engine reads and writes the same memory in no order");
    }
    // The formats the engine is given: the texture's own, or -- for a copy of a format whose intermediate is not worked
    // out below, pixel for pixel and unscaled -- a format of the same size that moves the bits as they are: 8-bit unorm
    // for 1, 2 and 4 bytes (a unorm8 copy is exact), 32-bit uint pairs and quads for 8 and 16. RGBA8Snorm and
    // RGBA16Unorm, which Resident Evil 4 uploads, go that way; nothing about them is converted, so nothing can be wrong.
    a6xx_format srcFmt = sf.fmt6, dstFmt = colorFmt(df);
    a3xx_color_swap srcSwap = sf.swap, dstSwap = df.swap;
    bool dstInt = df.element == kElemInt, dstUint = df.element == kElemUint;
    uint32_t ifmt;
    switch (df.fmt6) {
    case FMT6_A8_UNORM: case FMT6_8_UNORM: case FMT6_8_8_UNORM: case FMT6_8_8_8_8_UNORM: case FMT6_5_6_5_UNORM: case FMT6_5_5_5_1_UNORM:
        ifmt = R2D_UNORM8;
        break;
    case FMT6_16_FLOAT: case FMT6_16_16_FLOAT: case FMT6_16_16_16_16_FLOAT: case FMT6_11_11_10_FLOAT: case FMT6_10_10_10_2_UNORM: ifmt = R2D_FLOAT16; break;
    case FMT6_32_FLOAT: case FMT6_32_32_FLOAT: case FMT6_32_32_32_32_FLOAT: ifmt = R2D_FLOAT32; break;
    case FMT6_32_UINT: case FMT6_32_32_32_32_UINT: ifmt = R2D_INT32; break;
    default: {
        const uint32_t bpp = df.bytesPerPixel;
        if (scaled || linear || src.samples() != 1 || sf.bytesPerPixel != bpp || df.blockW != 1 || sf.blockW != 1 ||
            (bpp != 1 && bpp != 2 && bpp != 4 && bpp != 8 && bpp != 16)) {
            return refuse(why, std::string("a copy of ") + df.name + ": the 2D engine's intermediate format for it is not worked out here, and the copy " +
                                   "is not one of the same size pixel for pixel that could move the bits as they are");
        }
        srcFmt = dstFmt = bpp == 1 ? FMT6_8_UNORM : bpp == 2 ? FMT6_8_8_UNORM : bpp == 4 ? FMT6_8_8_8_8_UNORM : bpp == 8 ? FMT6_32_32_UINT : FMT6_32_32_32_32_UINT;
        srcSwap = dstSwap = WZYX;
        dstInt = false;
        dstUint = bpp >= 8;
        ifmt = bpp >= 8 ? R2D_INT32 : R2D_UNORM8;
        break;
    }
    }
    // an sRGB format filtered in linear space reads and writes through the sRGB conversion (and the UNORM8_SRGB
    // intermediate, r2d_setup_common); a copy, scaled or not, otherwise moves the stored bytes as they are
    const bool srgb = linear && scaled && sf.srgb;
    if (srgb) ifmt = R2D_UNORM8_SRGB;
    tableStart(tableCpu);
    passStart(stream, DL.width, DL.height, table, o);
    const uint32_t blit = rb2dBlitCntlCopy(dstFmt, ifmt) | (o.rotate2d & A6XX_RB_2D_BLIT_CNTL_ROTATE__MASK);
    reg(stream, REG_A6XX_RB_2D_UNKNOWN_8C01, 0);
    reg(stream, REG_A6XX_RB_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_GRAS_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_SP_2D_DST_FORMAT, sp2dDstFormat(dstFmt, dstInt, dstUint, srgb));
    // the source rectangle then the destination one: six consecutive registers (BR inclusive in both)
    regs(stream, REG_A6XX_GRAS_2D_SRC_TL_X, {gras2dSrc(s.x), gras2dSrc(s.x + s.w - 1), gras2dSrc(s.y), gras2dSrc(s.y + s.h - 1), regXY(d.x, d.y),
                                            regXY(d.x + d.w - 1, d.y + d.h - 1)});
    const uint64_t from = src.levelAddress(srcLevel), to = dst.levelAddress(dstLevel);
    const a3xx_msaa_samples srcSamples = src.samples() == 4 ? MSAA_FOUR : src.samples() == 2 ? MSAA_TWO : MSAA_ONE;
    const uint32_t srcInfo = sp2dSrcInfo(srcFmt, srcSwap, srgb, linear && scaled) | A6XX_SP_PS_2D_SRC_INFO_SAMPLES(srcSamples) |
                             (srcSamples != MSAA_ONE && sf.element == kElemFloat ? A6XX_SP_PS_2D_SRC_INFO_SAMPLES_AVERAGE : 0u);
    if (src.compressed()) {
        // out of a UBWC layout (r2d_src over a UBWC view, tu_clear_blit.cc:268-301; fdl6_view_init's SP_PS_2D_SRC_INFO,
        // fd6_view.c:320-332): TILE6_3, WZYX (the layout's order; the destination's swap puts a BGRA texture's back),
        // FLAGS, and the flag buffer in SP_PS_2D_SRC_FLAGS
        const uint32_t tiled = (srcInfo & ~(A6XX_SP_PS_2D_SRC_INFO_TILE_MODE__MASK | A6XX_SP_PS_2D_SRC_INFO_COLOR_SWAP__MASK)) |
                               field(TILE6_3, A6XX_SP_PS_2D_SRC_INFO_TILE_MODE__SHIFT, A6XX_SP_PS_2D_SRC_INFO_TILE_MODE__MASK) |
                               field(WZYX, A6XX_SP_PS_2D_SRC_INFO_COLOR_SWAP__SHIFT, A6XX_SP_PS_2D_SRC_INFO_COLOR_SWAP__MASK) | A6XX_SP_PS_2D_SRC_INFO_FLAGS;
        regs(stream, REG_A6XX_SP_PS_2D_SRC_INFO, {tiled, sp2dSrcSize(SL.width, SL.height), uint32_t(from), uint32_t(from >> 32), sp2dSrcPitch(uint32_t(SL.pitch))});
        regs(stream, REG_A6XX_SP_PS_2D_SRC_FLAGS, {uint32_t(src.flagAddress()), uint32_t(src.flagAddress() >> 32), A6XX_SP_PS_2D_SRC_FLAGS_PITCH(src.flagPitch())});
    } else {
        // (a stencil plane: the same words with the tile mode TILE6_3 and no flags)
        const uint32_t plain = stencilSrc ? (srcInfo & ~A6XX_SP_PS_2D_SRC_INFO_TILE_MODE__MASK) |
                                                field(TILE6_3, A6XX_SP_PS_2D_SRC_INFO_TILE_MODE__SHIFT, A6XX_SP_PS_2D_SRC_INFO_TILE_MODE__MASK)
                                          : srcInfo;
        regs(stream, REG_A6XX_SP_PS_2D_SRC_INFO, {plain, sp2dSrcSize(SL.width, SL.height), uint32_t(from),
                                                  uint32_t(from >> 32), sp2dSrcPitch(uint32_t(SL.pitch))});
        regs(stream, REG_A6XX_SP_PS_2D_SRC_FLAGS, {0, 0, 0});
    }
    if (dst.compressed()) {
        // into a UBWC layout (r2d_dst over a UBWC view, tu_clear_blit.cc; fdl6_view_init's RB_2D_DST_INFO): TILE6_3, WZYX
        // (the layout's order, the source's swap reordering a BGRA texture's bytes into it), FLAGS, and its flag buffer
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(dstFmt, TILE6_3, WZYX, srgb) | A6XX_RB_2D_DST_INFO_FLAGS, uint32_t(to), uint32_t(to >> 32),
                                                A6XX_RB_2D_DST_PITCH(uint32_t(DL.pitch))});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {uint32_t(dst.flagAddress()), uint32_t(dst.flagAddress() >> 32), A6XX_RB_2D_DST_FLAGS_PITCH(dst.flagPitch())});
    } else {
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(dstFmt, TILE6_LINEAR, dstSwap, srgb), uint32_t(to), uint32_t(to >> 32), A6XX_RB_2D_DST_PITCH(uint32_t(DL.pitch))});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {0, 0, 0});
    }
    command1(stream, CP_BLIT, cpBlit0(BLIT_OP_SCALE));
    // what a Clear's fill does after it, and then the pass's tail: the copy is in memory when the next thing reads it
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableClearFlushAt, kClearFlushValue, false);
    waitForWord(stream, table + kTableClearFlushAt, kClearFlushValue);
    event(stream, PC_CCU_INVALIDATE_COLOR);
    stream.waitForIdle();
    passTail(stream, table, o, false);
    return true;
}

void encodeBytes(pm4::Stream& stream, uint64_t from, uint64_t to, uint64_t length, uint64_t table, uint8_t* tableCpu, const Options& o) {
    constexpr uint32_t kRow = 0x4000;   // the widest row: GRAS_2D_*'s 14-bit x, and the size turnip keeps x + width under
    tableStart(tableCpu);
    passStart(stream, kRow, 1, table, o);
    const uint32_t blit = rb2dBlitCntlCopy(FMT6_8_UNORM, R2D_UNORM8);
    reg(stream, REG_A6XX_RB_2D_UNKNOWN_8C01, 0);
    reg(stream, REG_A6XX_RB_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_GRAS_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_SP_2D_DST_FORMAT, sp2dDstFormat(FMT6_8_UNORM, false, false, false));
    while (length != 0) {
        const uint32_t sx = uint32_t(from & 63), dx = uint32_t(to & 63);
        const uint32_t w = uint32_t(std::min<uint64_t>(length, kRow - std::max(sx, dx)));
        const uint64_t sbase = from & ~uint64_t(63), dbase = to & ~uint64_t(63);
        // one row each, its pitch the row rounded up to 64 bytes (a row of one is never stepped past, but the pitch
        // still says how wide a row is)
        const uint32_t spitch = (sx + w + 63) & ~63u, dpitch = (dx + w + 63) & ~63u;
        regs(stream, REG_A6XX_GRAS_2D_SRC_TL_X, {gras2dSrc(sx), gras2dSrc(sx + w - 1), gras2dSrc(0), gras2dSrc(0), regXY(dx, 0), regXY(dx + w - 1, 0)});
        regs(stream, REG_A6XX_SP_PS_2D_SRC_INFO, {sp2dSrcInfo(FMT6_8_UNORM, WZYX, false, false), sp2dSrcSize(sx + w, 1), uint32_t(sbase),
                                                  uint32_t(sbase >> 32), sp2dSrcPitch(spitch)});
        regs(stream, REG_A6XX_SP_PS_2D_SRC_FLAGS, {0, 0, 0});
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(FMT6_8_UNORM, TILE6_LINEAR, WZYX, false), uint32_t(dbase), uint32_t(dbase >> 32), A6XX_RB_2D_DST_PITCH(dpitch)});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {0, 0, 0});
        command1(stream, CP_BLIT, cpBlit0(BLIT_OP_SCALE));
        from += w;
        to += w;
        length -= w;
    }
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableClearFlushAt, kClearFlushValue, false);
    waitForWord(stream, table + kTableClearFlushAt, kClearFlushValue);
    event(stream, PC_CCU_INVALIDATE_COLOR);
    stream.waitForIdle();
    passTail(stream, table, o, false);
}

}  // namespace render

namespace {
std::atomic<unsigned> gMemorylessTrace{0};
// the memoryless attachments of PASS whose scratch holds pixels now (Texture::memoryValid): what a load of them reads
uint32_t memorylessValid(const RenderPass& pass) {
    uint32_t v = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
        if (t != nullptr && t->memoryless() && t->memoryValid()) v |= 1u << i;
    }
    return v;
}
// the memoryless attachments of PASS
uint32_t memorylessOf(const RenderPass& pass) {
    uint32_t m = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
        if (t != nullptr && t->memoryless()) m |= 1u << i;
    }
    return m;
}
// the attachments a draw reads as it draws: those its stage fetches (FETCHED), and those it draws with blending or with a write mask
// that keeps part of the old pixel
uint32_t attachmentsRead(const Program& program, const RenderPass& pass, uint32_t fetched) {
    uint32_t r = fetched;
    const uint32_t drawn = render::drawnAttachments(program, pass);
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (((drawn >> i) & 1) == 0) continue;
        const ColorBlend& cb = i == 0 ? program.blend : program.moreBlend[i - 1];
        if (cb.enabled || (cb.writeMask & 0xf) != 0xf) r |= 1u << i;
    }
    return r;
}
// one line for a closed pass that holds a memoryless attachment: how it was drawn and what its attachments did (metal_mltrace=N, the first N).
// VALID: those whose scratch held pixels as the pass began (before its own store), i.e. whether its load could read anything
// ZEROED: those a sysmem head filled with zeros as the pass began (drawWith: read before anything wrote them)
void traceMemoryless(const char* how, const RenderPass& pass, const render::GmemPlan* plan, uint32_t written, uint32_t read, uint32_t load, uint32_t store, bool goesOn,
                     uint32_t draws, uint32_t fetches, uint32_t valid, uint32_t zeroed = 0) {
    if (gMemorylessTrace.load(std::memory_order_relaxed) == 0) return;
    bool any = false;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
        any = any || (t != nullptr && t->memoryless());
    }
    if (!any) return;
    // (a countdown that never wraps: two threads closing passes at once take one line each, and none past N)
    unsigned left = gMemorylessTrace.load(std::memory_order_relaxed);
    do {
        if (left == 0) return;
    } while (!gMemorylessTrace.compare_exchange_weak(left, left - 1, std::memory_order_relaxed));
    char line[512];
    int n = std::snprintf(line, sizeof line, "hakios-metal: mltrace: %s, %u draws (%u fetching), written %#x read %#x load %#x store %#x zeroed %#x%s; dead %#x unplanned %#x;", how, draws,
                          fetches, written, read, load, store, zeroed, goesOn ? " goes on" : "", plan != nullptr ? plan->dead : 0u, plan != nullptr ? plan->unplanned : 0u);
    for (uint32_t i = 0; i < kMaxColorOutputs && n > 0 && size_t(n) < sizeof line - 80; i++) {
        const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
        if (t == nullptr) continue;
        const LoadAction la = i == 0 ? pass.load : pass.more[i - 1].load;
        const StoreAction sa = i == 0 ? pass.store : pass.more[i - 1].store;
        n += std::snprintf(line + n, sizeof line - size_t(n), " [%u %ux%u f%u%s ld%u st%u%s]", i, t->width(), t->height(), unsigned(t->format()), t->memoryless() ? " ML" : "",
                           unsigned(la), unsigned(sa), t->memoryless() ? (((valid >> i) & 1) ? " valid" : " unvalid") : "");
    }
    std::fprintf(stderr, "%s\n", line);
}
}  // namespace

namespace {
// boot-arg metal_deadmrt=0 (HAKIOS_METAL_DEADMRT, set by the plug-in; default 1: on): no attachment is dead (GmemPlan::dead), each keeps its bin and its writes
bool deadMrtOn() {
    static const bool on = [] { const char* e = getenv("HAKIOS_METAL_DEADMRT"); return e == nullptr || e[0] != '0'; }();
    return on;
}
// boot-arg metal_conddraws=0 (HAKIOS_METAL_CONDDRAWS, default 1: on): a tile no primitive reaches runs its draws' words and its fetch's cache invalidation all the same
bool condDrawsOn() {
    static const bool on = [] { const char* e = getenv("HAKIOS_METAL_CONDDRAWS"); return e == nullptr || e[0] != '0'; }();
    return on;
}
}  // namespace

namespace render::sw {
void readSwitches() {
    static const bool once = [] {
        auto off = [](const char* name) { const char* e = getenv(name); return e != nullptr && e[0] == '0'; };
        if (off("HAKIOS_METAL_BULK_APPEND")) bulkAppend = false;
        if (off("HAKIOS_METAL_BIND_SCRATCH")) bindScratch = false;
        if (off("HAKIOS_METAL_DELTA_MEMO")) deltaMemo = false;
        if (off("HAKIOS_METAL_KEY_FAST")) keyFast = false;
        if (off("HAKIOS_METAL_PROG_STICKY")) progSticky = false;
        return true;
    }();
    (void)once;
}
}  // namespace render::sw

// a pass's words onto the command buffer's stream, packet by packet, behind a NOP that marks where an encoder began
// (for whoever reads the stream back)
void appendStream(pm4::Stream& to, const pm4::Stream& from) {
    const std::vector<uint32_t>& w = from.words();
    to.packet(pm4::kNop, nullptr, 0);
    if (render::sw::bulkAppend) {
        // metal_bulk_append=0 turns this off. A stream this process wrote holds packets that re-encode to the very words they
        // came as (registers() and packet() write the headers the encoder's own way), so the packet-by-packet copy below, which
        // decoded each header and wrote it again with a resize and a word loop a packet, put out the same words as one append.
        // A draw's body is ~25 register packets and ~14 load packets, 359 words (tools/bench_draw.cpp): 40 copies a draw. Only
        // a header the copy would have changed -- a register packet with more than kMaxType4Count words, which registers()
        // splits, or a word that is no header -- keeps the old loop.
        bool plain = true;
        for (size_t i = 0; i < w.size();) {
            const pm4::Header h = pm4::decodeOwn(w[i]);
            if (h.kind == pm4::Header::kBad || (h.kind == pm4::Header::kRegisters && h.count > pm4::kMaxType4Count) || i + 1 + h.count > w.size()) {
                plain = false;
                break;
            }
            i += 1 + h.count;
        }
        if (plain) {
            to.append(w.data(), w.size());
            return;
        }
    }
    for (size_t i = 0; i < w.size();) {
        pm4::Header h = pm4::decodeOwn(w[i]);
        if (h.kind == pm4::Header::kRegisters) {
            to.registers(h.reg, &w[i + 1], h.count);
        } else {
            to.packet(h.opcode, h.count ? &w[i + 1] : nullptr, h.count);
        }
        i += 1 + h.count;
    }
}

// appendStream for the draws of one pass, leaving out every register write that puts the value the register already
// holds from earlier in the pass (REGS, as written so far). A draw re-emits all of its state -- 519 of a lone draw's 588
// words are register writes -- and CoreAnimation's draws in one pass differ in a handful, while the command processor's
// time for a draw (12.4 us measured, probe "pass cost") goes on reading them. Written whatever it holds: a register
// that is a command (HLSQ_INVALIDATE_CMD). Forgotten: everything, at a packet that may change registers behind the
// stream's back -- anything but the waits, loads, draws, events and markers a draw is made of.
bool appendDeduped(pm4::Stream& to, const pm4::Stream& from, CommandBuffer::RegShadow& regs) {
    bool forgot = false;
    using namespace a6xx;
    const std::vector<uint32_t>& w = from.words();
    to.packet(pm4::kNop, nullptr, 0);
    // metal_bulk_append=0 turns off the run copy: every command packet then goes through to.packet() on its own, as before.
    // A run is the command (type-7) packets between two register packets; they are copied as they stand, in one append, where
    // each was decoded and written again (a draw's 14 load and draw packets, ~330 of its 359 words, were 14 resizes and word
    // loops). The words out are the same: packet() writes the header the encoder wrote, and a packet whose count a header
    // cannot hold does not occur in a stream the encoder made. Register packets (the part the shadow decides) are as before.
    const bool bulk = render::sw::bulkAppend;
    size_t runFrom = 0, runTo = 0;   // (words [runFrom, runTo) of W wait to be copied)
    auto flush = [&]() {
        if (runTo > runFrom) to.append(&w[runFrom], runTo - runFrom);
        runFrom = runTo = 0;
    };
    for (size_t i = 0; i < w.size();) {
        pm4::Header h = pm4::decodeOwn(w[i]);
        if (h.kind == pm4::Header::kRegisters) {
            flush();
            uint32_t runStart = 0, runLen = 0;
            for (uint32_t k = 0; k < h.count; k++) {
                const uint32_t reg = h.reg + k, value = w[i + 1 + k];
                const bool same = regs.hold(reg, value) && reg != REG_A6XX_HLSQ_INVALIDATE_CMD;
                if (!same && render::phase::on) render::phase::regWordsOut++;
                if (!same) {
                    if (runLen == 0) runStart = k;
                    runLen++;
                } else if (runLen != 0) {
                    to.registers(h.reg + runStart, &w[i + 1 + runStart], runLen);
                    runLen = 0;
                }
            }
            if (runLen != 0) to.registers(h.reg + runStart, &w[i + 1 + runStart], runLen);
            if (render::phase::on) render::phase::regWordsIn += h.count;
        } else {
            switch (h.opcode) {
            case pm4::kNop: case CP_WAIT_MEM_GTE: case CP_SKIP_IB2_ENABLE_GLOBAL: case CP_WAIT_FOR_IDLE: case CP_LOAD_STATE6_GEOM:
            case CP_LOAD_STATE6_FRAG: case CP_LOAD_STATE6: case CP_DRAW_INDX_OFFSET: case CP_DRAW_INDIRECT_MULTI: case CP_WAIT_REG_MEM:
            case CP_EVENT_WRITE: case CP_SET_MODE: case CP_SET_VISIBILITY_OVERRIDE: case CP_SET_MARKER: case CP_REG_TO_MEM:
            case pm4::kMemcpy: case pm4::kWaitMemWrites: case pm4::kWaitForMe:
                break;
            default:
                regs.clear();   // (CP_SET_DRAW_STATE and the like: what the registers hold is no longer known here)
                forgot = true;
                break;
            }
            if (bulk && h.kind == pm4::Header::kCommand && i + 1 + h.count <= w.size()) {
                if (runTo == runFrom) runFrom = i;
                runTo = i + 1 + h.count;
            } else {
                to.packet(h.opcode, h.count ? &w[i + 1] : nullptr, h.count);
            }
        }
        i += 1 + h.count;
    }
    flush();
    return forgot;
}

bool CommandBuffer::draw(const Program& program, const RenderPass& pass, const Draw& d, const Bindings& vsBindings, const Bindings& fsBindings,
                         const render::Options& options) {
    if (passSync_ == 0 && gmemTileWfi_) return drawWith(program, pass, d, vsBindings, fsBindings, options);
    // (the pass's tail by what its draws did: a program that stores to buffers keeps the cache flush, which is then a difference
    // between draws and so between passes of the same target)
    render::Options o = options;
    if (!gmemTileWfi_) o.gmemTileWfi = false;   // (metal_gmem_tile_wfi=0)
    if (passSync_ == 0) return drawWith(program, pass, d, vsBindings, fsBindings, o);
    o.tailSync = passSync_;
    o.tailKeepCacheFlush = (program.vs.k.numSsbos != 0 && (program.ssboWrites & 1)) || (program.fs.k.numSsbos != 0 && (program.ssboWrites & 2));
    for (const Kernel* k : {&program.vs.k, &program.fs.k}) {
        for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
            if (k->textures[i].kind == kTexImage) o.tailKeepCacheFlush = true;   // (stib: through the UCHE as a buffer's store is)
        }
    }
    return drawWith(program, pass, d, vsBindings, fsBindings, o);
}

bool CommandBuffer::drawWith(const Program& program, const RenderPass& pass, const Draw& d, const Bindings& vsBindings, const Bindings& fsBindings,
                             const render::Options& options) {
    if (status_ > kEnqueued) {
        return fail("draw after commit");
    }
    render::sw::readSwitches();   // (once)
    render::phase::Clock clk;
    // A compressed texture whose rows this processor changed since the GPU last copied them in (Texture::staging): the
    // copy first, by the 2D engine into the UBWC layout, in a pass of its own before this draw's
    if (!freshen(vsBindings, options) || !freshen(fsBindings, options)) return false;
    std::string why;
    // the null texture's slot is the front end's, not the application's: the queue's texture goes there, over anything
    // bound at that index (an application cannot know the index, so whatever it bound there was not meant for it)
    // The copies of the bindings made for a null texture or private memory below are this thread's own scratch, their vectors'
    // memory kept from draw to draw (metal_bind_scratch=0: locals, as before). A copy assignment into a Bindings that already has
    // room reuses it; a fresh local allocated up to three vectors (buffers, textures, samplers) and freed them a draw -- and
    // CoreAnimation's uber shaders declare texture slots a draw leaves empty, so the copy is made for most of its draws. Used
    // inside this call only (nothing keeps a pointer to them past drawWith's return; encodeInPass copies what it needs).
    static thread_local Bindings scratchVs, scratchFs;
    Bindings localVs, localFs;
    Bindings& vsWithNull = render::sw::bindScratch ? scratchVs : localVs;
    Bindings& fsWithNull = render::sw::bindScratch ? scratchFs : localFs;
    const Bindings* vsb = &vsBindings;
    const Bindings* fsb = &fsBindings;
    std::shared_ptr<Texture> null;
    // And so does a sampled slot the application left empty: an uber shader (chronod's widget renderer) declares
    // textures that the branches a given draw takes never read, and Metal lets such a slot go unbound. What a read of
    // it gives is undefined in Metal; here it is the null texture's zero, as Apple's GPUs answer. Both stages alike.
    for (const auto& [k, given, with, at] : {std::tuple<const Kernel*, const Bindings*, Bindings*, const Bindings**>{&program.vs.k, &vsBindings, &vsWithNull, &vsb},
                                             {&program.fs.k, &fsBindings, &fsWithNull, &fsb}}) {
        for (uint32_t i = 0; i < kMaxTextureSlots && i < k->numTextureSlots; i++) {
            const KernelTexture& kt = k->textures[i];
            if (kt.kind != kTexSampled || kt.fbTarget != 0) continue;
            const bool unbound = i >= given->textures.size() || given->textures[i] == nullptr;
            const bool measured = nullFsTextures_ && k == &program.fs.k;   // (setNullFsTextures: what a draw costs without its reads)
            if (!kt.isNull && !unbound && !measured) continue;
            if (null == nullptr && (null = queue_.nullTexture(&why)) == nullptr) {
                return fail(std::string("no null texture: ") + why);
            }
            if (*at != with) {
                *with = *given;
                *at = with;
            }
            if (with->textures.size() <= i) with->textures.resize(i + 1, nullptr);
            with->textures[i] = null.get();
            if (!kt.isNull) with->nullMask |= 1u << i;
        }
    }
    // private memory is the queue's too: a stage that wants some is given the queue's buffer, which the submission
    // names for writing (the stage spills into it)
    for (const auto& [k, from, to] : {std::tuple<const Kernel*, const Bindings**, Bindings*>{&program.vs.k, &vsb, &vsWithNull}, {&program.fs.k, &fsb, &fsWithNull}}) {
        if (k->pvtmemSize == 0) continue;
        PrivateMemory pm;
        std::shared_ptr<Buffer> scratch = queue_.privateMemory(k->pvtmemSize, k->pvtmemPerWave, &pm, &why);
        if (scratch == nullptr) {
            return fail(std::string("no private memory: ") + why);
        }
        if (*from != to) {
            *to = **from;
            *from = to;
        }
        to->privateMemory = pm;
        use(*scratch, true);
    }
    // the two programs' words, once per command buffer, and the draw's table, in pieces (command.hpp: Piece): a piece is
    // 256-byte aligned, so SP_xS_OBJ_START is 128-byte aligned as the ST6_SHADER preload wants it (tu_shader.cc:1313-1316)
    clk.mark(render::phase::kPre);
    const uint64_t vsProgram = programAddress(program.vs.k, &why);
    if (vsProgram == 0) {
        return fail(std::string("no memory for the vertex program: ") + why);
    }
    const uint64_t fsProgram = programAddress(program.fs.k, &why);
    if (fsProgram == 0) {
        return fail(std::string("no memory for the fragment program: ") + why);
    }
    Piece table;
    // (not zeroed: encodeDraw writes every word of it that a load or a flush reads)
    if (!piece(render::kTableBytes, &table, &why, false)) {
        return fail(std::string("no memory for the draw's table: ") + why);
    }
    clk.mark(render::phase::kPiece);
    // A draw into the open pass's attachments joins it: no batch start, no pass begin and no tail of its own, which a
    // pass per draw spent on every draw (the CCU flush and the cache flush waited for, each time). It joins when the
    // attachments are the same textures, it asks for no Clear (a Clear begins a pass), and the options are the same.
    // (the same level and slice of each: a draw into another face of the cube, or another layer of the depth array, is
    // another pass, whose attachments are other memory)
    bool joins = open_ != nullptr && !open_->sealed && open_->pass.color0 == pass.color0 && open_->pass.level == pass.level && open_->pass.slice == pass.slice &&
                 open_->pass.depth == pass.depth && open_->pass.depthLevel == pass.depthLevel && open_->pass.depthSlice == pass.depthSlice &&
                 open_->pass.stencil == pass.stencil && !(pass.stencil != nullptr && pass.stencilLoad == LoadAction::kClear) &&
                 pass.load != LoadAction::kClear &&
                 !(pass.depth != nullptr && pass.depthLoad == LoadAction::kClear) && pass.store == open_->pass.store &&
                 pass.depthStore == open_->pass.depthStore && std::memcmp(&open_->options, &options, sizeof options) == 0;
    for (uint32_t i = 0; joins && i < kMaxColorOutputs - 1; i++) {
        // (the attachments past 0 the same textures and stores, none asking for a Clear: the same pass)
        const ColorAttachment &a = pass.more[i], &b = open_->pass.more[i];
        joins = a.texture == b.texture && a.level == b.level && a.slice == b.slice && a.store == b.store && (a.texture == nullptr || a.load != LoadAction::kClear);
    }
    // GMEM is decided as a pass opens, before its first draw is encoded (a draw in a tile is encoded for the tile:
    // encodeInPass). A draw a tile cannot replay ends a GMEM pass and opens a sysmem one of its own.
    std::string gmemWhy;
    const bool tileable = options.gmem && gmem_ && render::gmemDrawOk(program, pass, d, *vsb, *fsb, &gmemWhy);
    // (a draw into an attachment the pass's like did not touch, which has no bin: the tiles end before it, as before a
    // draw they cannot replay, and the pass goes on in a pass of its own planned anew; its like's next time has a bin
    // for it -- closePass notes it as touched)
    const uint32_t needs = render::gmemNeeds(program, pass);
    // (a dead attachment's writes are dropped, not missed; a read of one is: GmemPlan::dead)
    // (by the stage's framebuffer-fetch slots themselves, not needs less what is drawn: a fetch of an attachment the same draw writes is a read too)
    uint32_t fetched = 0;
    for (uint32_t i = 0; i < kMaxTextureSlots && i < program.fs.k.numTextureSlots; i++) {
        if (program.fs.k.textures[i].fbTarget != 0) fetched |= 1u << (program.fs.k.textures[i].fbTarget - 1u);
    }
    const uint32_t deadNow = joins && open_->gmem ? open_->plan.dead : 0u;
    const uint32_t wanted = (needs & ~deadNow) | fetched;
    const bool missed = tileable && joins && open_->gmem && (wanted & open_->plan.unplanned) != 0;
    if (missed) {
        open_->missed |= wanted & open_->plan.unplanned;
        gmemWhy = "a draw into attachments " + std::to_string(wanted & open_->plan.unplanned) + ", which the pass's like had not touched: no bin";
    }
    // (a fetch of a dead attachment is noted whether or not the tiles can take the draw, and in a pass already gone to sysmem: its earlier draws'
    // writes to it were dropped, so the like must never have it dead again, or every frame would read what nothing wrote)
    if (joins && (fetched & open_->plan.dead) != 0) queue_.noteRead(open_->kind, open_->ordinal, fetched & open_->plan.dead);
    if (joins && open_->dual && !tileable) {
        // (recorded both ways: the pass goes on in sysmem, what it has so far onto the stream)
        gmemWhy_ = gmemWhy;
        appendStream(stream_, open_->sysStream);
        open_->sysStream.clear();
        open_->bodies.clear();
        open_->marks.clear();
        open_->dual = open_->gmem = false;
        pendingFill_ = 0;   // (the sysmem head did every Clear: a later fill would land on what the sysmem draws wrote)
    }
    if (joins && open_->gmem && (!tileable || missed)) {
        gmemWhy_ = gmemWhy;
        joins = false;
        open_->goesOn = true;
    }
    // A draw that reads a memoryless attachment its sysmem pass has nothing of yet (not valid as the pass began, not cleared or zeroed by
    // its head, no draw of it wrote it) reads its scratch's leftovers (ZERO_FILL below, which sees only a pass's first draw): it begins a pass
    // of its own, whose head zeroes it. Its scratch is memory, so what the draws before wrote there stays. (Not one recorded for tiles too:
    // the GMEM recording is kept as it is, and a dual pass taken as sysmem reads what it read before.)
    const uint32_t mlRead = attachmentsRead(program, pass, fetched) & memorylessOf(pass);
    if (joins && !open_->gmem && (mlRead & ~open_->mlDefined) != 0) {
        joins = false;
        counts_.zeroSplits++;
    }
    // A draw that does not join the open pass but Loads one of its attachments (the same texture, level and slice: the encoder's later draws, whose
    // Clear the plug-in spent and whose memoryless Load it keeps only past the first draw) goes on over it, and the open pass is the only holder of
    // what it drew there when the attachment is memoryless or its store is DontCare: tiles that kept it alone stored nothing, so the pass that
    // follows loaded nothing (a memoryless scratch never valid: its load dropped) or stale memory, and drew over that. As for a split
    // (goesOn) or a copy in the middle of the encoder (freshen), what the tiles wrote is stored. (metal_memoryless=2 stores memoryless ones anyway.)
    // An attachment the open pass had dead (GmemPlan::dead: its like never read it) had its writes dropped: the pass that goes on reads it, so a
    // fetch of it there is noted against the open pass's like (ORIGIN below), which then keeps it -- else it stayed dead for good, as the like
    // never saw the read, and every such frame drew over nothing.
    uint64_t originKind = 0;
    uint32_t originOrdinal = 0, originDead = 0;
    if (!joins && open_ != nullptr) {
        uint32_t continued = 0;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            const render::Attachment was = render::attachmentOf(open_->pass, i), now = render::attachmentOf(pass, i);
            if (now.texture == nullptr || now.texture != was.texture || now.level != was.level || now.slice != was.slice || now.load != LoadAction::kLoad) continue;
            continued |= 1u << i;
            const bool unkept = now.texture->memoryless() ? !(gmemOff_ & kGmemMemorylessReal) : was.store == StoreAction::kDontCare;
            if (unkept && open_->gmem && !open_->goesOn) {   // (a sysmem pass's pixels are in memory already)
                open_->goesOn = true;
                counts_.continuedStores++;
            }
        }
        if ((open_->plan.dead & continued) != 0) {
            originKind = open_->kind, originOrdinal = open_->ordinal, originDead = open_->plan.dead & continued;
        } else if ((open_->originDead & continued) != 0) {
            // (a chain of such passes: the first one's like is still the one to tell)
            originKind = open_->originKind, originOrdinal = open_->originOrdinal, originDead = open_->originDead & continued;
        }
    }
    if (!joins) {
        clk.mark(render::phase::kPlan);
        closePass();
        clk.mark(render::phase::kClose);
    }
    // (attachments the pass just closed left uncleared -- deferred fills, below -- that the next one loads: the same textures, a Load; it
    // fills them in its head. After closePass: a dual pass it turned sysmem did them all and dropped them. A draw that joins never needs one: a draw into an attachment the plan has no bin for ends the pass)
    uint32_t fill = 0, deferred = 0;
    if (!joins && pendingFill_ != 0) {
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            if (((pendingFill_ >> i) & 1) == 0) continue;
            const render::Attachment was = render::attachmentOf(pendingFillPass_, i), now = render::attachmentOf(pass, i);
            if (now.texture == was.texture && now.level == was.level && now.slice == was.slice && now.load == LoadAction::kLoad) fill |= 1u << i;
        }
        pendingFill_ = 0;
    }
    render::GmemPlan plan;
    bool gmem = false, dual = false;
    uint64_t tuneKey = 0, kind = 0;
    uint32_t ordinal = 0;
    if (joins) {
        gmem = open_->gmem;
        dual = open_->dual;
        plan = open_->plan;
    } else if (options.gmem && gmem_) {
        gmem = render::gmemPlan(pass, &plan, &gmemWhy_, ~0u, gmemMsaa_) && tileable;
        if (!tileable) gmemWhy_ = gmemWhy;
        if (gmem && gmemMinDraws_ != 0) {
            // Both ways, unless this pass's like has had few draws for a while: then it is sysmem and recorded only so
            // (a light pass is most of CoreAnimation's, and recording each of its draws twice was 7.5 us a draw on the
            // phone). By the peak of its recent times, not the last: an animation's heavy passes come between light
            // ones of the same place, and judged by the last time, passes of 80 to 92 draws went to sysmem (the tour's
            // GPU time 2.98 s to 4.42). One that grows past the bar after all stays in sysmem this once.
            kind = render::tuneKeyOf(pass);
            ordinal = ordinals_[kind]++;
            const uint32_t peak = queue_.peakDraws(kind, ordinal), last = queue_.lastDraws(kind, ordinal);
            if (peak != 0 && peak < gmemMinDraws_ / 2) {
                gmem = false;
                gmemWhy_ = "its like weighed " + std::to_string(peak) + " at most lately (draws, fetching ones weighted)";
            } else if (last >= gmemMinDraws_ && !(gmemOff_ & kGmemAlwaysDual)) {
                // ...and tiles alone for one whose like cleared the bar last time (and so at its peak): the home screen's
                // main pass, some 100 draws every frame, was recorded twice for the one recording closePass then took --
                // the second the window server's processor time in the frame's chain, which waits for the GPU and then
                // encodes. One that comes out light after all is drawn in tiles this once, as the bar's other side of
                // the same guess.
            } else {
                dual = true;
            }
        } else if (gmem && tuning_) {
            // (by what the pass draws into, not where: the plug-in draws into a fresh copy of a surface each frame; and by
            // its place in the buffer and how many draws it had last time, as a class of 1, 2-15, 16-63, 64-127, more:
            // SpringBoard's passes of 80 draws took 13.8 to 16 ms in GMEM against 18.6 to 30.7 in sysmem, its passes of
            // 46 draws 8 to 10 against 7.7 to 8, its light passes 5 against 0.13)
            kind = render::tuneKeyOf(pass);
            ordinal = ordinals_[kind]++;
            const uint32_t last = queue_.lastDraws(kind, ordinal);
            const uint32_t cls = last <= 1 ? 0 : last < 16 ? 1 : last < 64 ? 2 : last < 128 ? 3 : 4;
            tuneKey = (kind * 0x100000001b3ull ^ (uint64_t(ordinal) << 8 | cls)) | 1;
            gmem = queue_.preferGmem(tuneKey);
        }
        // GMEM shared among the attachments the pass's like has touched lately, and those this draw needs and the pass
        // clears, rather than among all it has (gmemPlan's LIKELY): CoreAnimation's main pass in 38 bins, not 56
        if (gmem && kind != 0 && !(gmemOff_ & (kGmemEveryAttachment | kGmemNoLikely))) {
            uint32_t likely = queue_.likelyTouched(kind, ordinal), attached = 0;
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
                if (t == nullptr) continue;
                attached |= 1u << i;
                if (!gmemClear2d_ && (i == 0 ? pass.load : pass.more[i - 1].load) == LoadAction::kClear) likely |= 1u << i;
            }
            // (an attachment past 0 that the pass does not load (Clear only where the 2D fill stands in for the tile's clear), stores by
            // nothing and that its like has never read by a framebuffer fetch: GmemPlan::dead -- not on a first sight, everRead ~0u,
            // nor where this draw's fetch wants it. Boot-arg metal_deadmrt=0 / metal_gmem_off bit 31: none, as before)
            uint32_t dead = 0;
            const uint32_t read = queue_.everRead(kind, ordinal);
            for (uint32_t i = 1; i < kMaxColorOutputs && deadMrtOn() && !(gmemOff_ & kGmemKeepDead) && read != ~0u; i++) {
                const ColorAttachment& a = pass.more[i - 1];
                if (a.texture != nullptr && a.load != LoadAction::kLoad && (a.load != LoadAction::kClear || gmemClear2d_) && (a.store == StoreAction::kDontCare || a.texture->memoryless()) &&
                    ((read >> i) & 1) == 0 && ((fetched >> i) & 1) == 0) {
                    dead |= 1u << i;
                }
            }
            likely = (likely | needs) & ~dead;
            render::GmemPlan narrow;
            std::string unused;
            if ((attached & ~likely) != 0 && render::gmemPlan(pass, &narrow, &unused, likely, gmemMsaa_)) {
                narrow.dead = dead & narrow.unplanned;
                plan = narrow;
            }
        }
    }
    clk.mark(render::phase::kPlan);
    // A GMEM pass that no sysmem recording stands beside encodes a memoryless attachment's address as the Gpu's sink and binds it no memory (Texture::Unbacked):
    // its tiles neither load nor store it. Any other pass -- sysmem, or recorded both ways -- binds the scratch as it asks for the address
    const uint32_t memoryless_ = memorylessOf(pass);
    uint32_t zeroFill = 0, mlValidAtOpen = 0;   // (a pass that opens: its memoryless attachments its sysmem head zeroes, and those valid before it)
    std::optional<Texture::Unbacked> unbacked;
    const bool mlReal = (gmemOff_ & kGmemMemorylessReal) != 0;   // (metal_memoryless=2: lazily made, but in tiles as real memory is: scratch bound, written ones stored)
    if (memoryless_ != 0 && gmem && !dual && !mlReal) unbacked.emplace();
    // the sink buffers an address was recorded in, used and kept as any buffer the commands name, whichever way this call returns
    struct SinkHold {
        CommandBuffer* cb;
        ~SinkHold() {
            for (const std::shared_ptr<Buffer>& s : Texture::takeSinks()) {
                cb->use(*s, true);
                cb->keep(s);
            }
        }
    } sinkHold{this};
    Piece passTable;
    pm4::Stream& head = drawHead_;
    pm4::Stream& headSys = drawHeadSys_;
    head.clear();
    headSys.clear();
    pm4::Stream& body = drawBody_;
    pm4::Stream& bodySys = drawBodySys_;
    body.clear();
    bodySys.clear();
    if (!joins) {
        if (!piece(render::kTableBytes, &passTable, &why)) {
            return fail(std::string("no memory for the pass's table: ") + why);
        }
        // A memoryless attachment a sysmem head draws on that nothing has written yet, and whose pass reads it (a fetch, or a blend or write
        // mask that keeps the old pixels), reads its scratch: a buffer the texture cache recycled, not zeroed (Texture::tryBindScratch), with
        // what some other texture left in it. The tiles' bin holds nothing of the kind, nor did the first scratch of a boot (the kernel's zeros):
        // the lock-screen clock drew right at first and over leftovers after. Its head fills it with zeros, as a Clear of 0 would (not an
        // attachment the pass clears, nor one a pass wrote: its pixels are the app's). Only attachments the first draw reads: a pass that
        // writes one whole (CoreAnimation's full-screen ones) moves no byte more.
        // (a later draw that first reads one ends the pass and begins another, which zeroes it: the split above)
        mlValidAtOpen = memorylessValid(pass);
        for (uint32_t i = 0; i < kMaxColorOutputs && memoryless_ != 0 && (!gmem || dual); i++) {
            if (((mlRead >> i) & 1) == 0 || ((mlValidAtOpen >> i) & 1) != 0 || (i == 0 ? pass.load : pass.more[i - 1].load) == LoadAction::kClear) continue;
            zeroFill |= 1u << i;
        }
        RenderPass zeroPass;
        if (zeroFill != 0) {
            zeroPass = pass;
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                if (((zeroFill >> i) & 1) == 0) continue;
                LoadAction& la = i == 0 ? zeroPass.load : zeroPass.more[i - 1].load;
                double* cc = i == 0 ? zeroPass.clearColor : zeroPass.more[i - 1].clearColor;
                render::ClearWords w;
                std::string unused;
                cc[0] = cc[1] = cc[2] = cc[3] = 0;
                if (!render::clearWords((i == 0 ? pass.color0 : pass.more[i - 1].texture)->info(), cc, &w, &unused)) {
                    zeroFill &= ~(1u << i);   // (a format with no fill words: left as it was)
                    continue;
                }
                la = LoadAction::kClear;
            }
        }
        for (uint32_t i = 0; i < kMaxColorOutputs && memoryless_ != 0 && (mlReal || !(gmem && !dual)); i++) {
            // (a pass drawn in sysmem, or recorded so too: its memoryless attachments' scratch now, where the draw can still be refused)
            const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
            if (((memoryless_ >> i) & 1) != 0 && !t->tryBindScratch(&why)) {
                return fail("no memory for a memoryless attachment's scratch: " + why);
            }
        }
        if (gmem) {
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
                const LoadAction la = i == 0 ? pass.load : pass.more[i - 1].load;
                const StoreAction sa = i == 0 ? pass.store : pass.more[i - 1].store;
                const double* cc = i == 0 ? pass.clearColor : pass.more[i - 1].clearColor;
                // (gmemClear2d_: an attachment no draw of the pass's like writes or reads has no bin, and its clear is the 2D engine's fill
                // in the pass's head -- encodeBegin's clearAll, for every attachment not named here -- and not a tile's)
                // (...and not even that when nothing keeps it, a DontCare store -- CoreAnimation's RGBA16Float screen and path mask, memoryless,
                // 12 bytes a pixel, 18 MB of fill a pass that nothing reads: left undone. A draw that wants it ends the pass (unplanned:
                // no bin), and the pass that goes on loads it, so fills it first: FILL above. metal_gmem_off 1048576: filled as before)
                if (gmemClear2d_ && ((plan.unplanned >> i) & 1) != 0) {
                    // (a memoryless attachment is kept by nothing whatever its store action says: Metal stores none)
                    if (t != nullptr && la == LoadAction::kClear && (sa == StoreAction::kDontCare || t->memoryless()) && !(gmemOff_ & kGmemFillUnkept)) deferred |= 1u << i;
                    continue;
                }
                if (t != nullptr && la == LoadAction::kClear && render::gmemClearWords(t->info(), cc, gmemClearWords_[i])) gmemClears_ |= 1u << i;
            }
        }
        if (gmem && !dual && memoryless_ != 0) {
            // A memoryless attachment of a GMEM pass has no memory, unless the pass's head writes into it: the 2D fill of a Clear no tile
            // does (the format has no clear words) and the fill of what the pass before it left uncleared. Those bind the scratch now
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
                if (t == nullptr || !t->memoryless() || t->hasBacking()) continue;
                const LoadAction la = i == 0 ? pass.load : pass.more[i - 1].load;
                if (((fill >> i) & 1) != 0 || (la == LoadAction::kClear && (((gmemClears_ | deferred) >> i) & 1) == 0)) {
                    if (!t->tryBindScratch(&why)) {
                        gmemClears_ = 0;
                        return fail("no memory for a memoryless attachment's scratch: " + why);
                    }
                    t->setMemoryValid();
                }
            }
        }
        if (!render::encodeBegin(head, gmem ? pass : (zeroFill != 0 ? zeroPass : pass), passTable.gpuAddress(), passTable.contents(), &why, options, gmemClears_ | deferred, &pendingFillPass_, fill) ||
            (dual && !render::encodeBegin(headSys, zeroFill != 0 ? zeroPass : pass, passTable.gpuAddress(), passTable.contents(), &why, options, 0, &pendingFillPass_, fill))) {
            gmemClears_ = 0;
            return refuseWork(why);
        }
    }
    clk.mark(render::phase::kBegin);
    render::Options encodeOptions = options;
    encodeOptions.deadMrt = gmem ? uint8_t(plan.dead) : uint8_t(0);
    // The register state a draw's inputs decide in groups (render::GroupCache) is tracked per pass: a group is encoded only for a key
    // the pass has not seen, and written as what changed since the last draw (nothing when the key is the same). Not with
    // setFullState, or when the pass does not deduplicate: every draw then encodes all of its state (with dedupRegs, as before
    // leaves out what a register holds).
    // The program key is what the program and the options decide (the kernels' words by address -- the same assumption
    // programAddress's cache makes -- and size, the sample count, the blending, the options), which most groups' keys start with.
    // (a member's vector, its memory kept from draw to draw: a key made with a heap allocation a draw is one more malloc and free)
    const bool grouped = options.dedupRegs && !fullState_ && (joins ? open_->options.dedupRegs : true);
    render::GroupCache *groupsBody = nullptr, *groupsSys = nullptr;
    if (grouped) {
        // (a stack buffer: the program, its blending of attachment 0 and of the ones past it the stage writes, and the options)
        uint8_t key[2 * sizeof(void*) + 3 * sizeof(uint32_t) + kMaxColorOutputs * sizeof(ColorBlend) + sizeof(render::Options)];
        size_t keyBytes = 0;
        auto add = [&](const void* p, size_t n) { memcpy(key + keyBytes, p, n); keyBytes += n; };
        const void* ptrs[2] = {program.vs.k.words, program.fs.k.words};
        const uint32_t sizes[3] = {program.vs.k.numWords, program.fs.k.numWords, program.samples};
        add(ptrs, sizeof ptrs);
        add(sizes, sizeof sizes);
        add(&program.blend, sizeof program.blend);
        add(program.moreBlend, sizeof(ColorBlend) * (std::min<uint32_t>(program.fs.numColorOutputs, kMaxColorOutputs) > 1 ? std::min<uint32_t>(program.fs.numColorOutputs, kMaxColorOutputs) - 1 : 0));
        add(&encodeOptions, sizeof encodeOptions);
        if (joins) {
            groupsBody = open_->gmem ? &open_->bodyGroups : &open_->groups;
            groupsSys = &open_->groups;
        } else {
            newBody_.reset();
            newSys_.reset();
            groupsBody = &newBody_;
            groupsSys = &newSys_;
        }
        groupsBody->begin();
        // (a pass whose draws the tiles skip by visibility, binned, keeps the draws' own whole state: what a skipped draw leaves in the
        // registers is not what the next draw's delta assumes)
        const bool binned = gmem && (options.gmemBinning || gmemBinning_) && queue_.binningOk() && options.gmemBinningStage < 3;
        groupsBody->mask = binned && !(dirtyGroups_ & render::kTrackBinned) ? 0u : dirtyGroups_ & render::kAllGroups;
        groupsSys->mask = dirtyGroups_ & render::kAllGroups;
        groupsBody->setProgramKey(key, keyBytes, &program.vs, &program.fs, sizeof(Stage), &program);
        if (dual || (joins && open_->dual)) {
            groupsSys->begin();
            groupsSys->setProgramKey(key, keyBytes, &program.vs, &program.fs, sizeof(Stage), &program);
        }
    }
    clk.mark(render::phase::kGroups);
    if (fetchBarrierLean_) encodeOptions.fbReadBarrierLean = true;
    if (gmemOff_ & kGmemFetchBarrier) encodeOptions.fbReadOrdered = false;
    if (gmemOff_ & kGmemSysmemUnordered) encodeOptions.fbReadOrderedSysmem = false;
    if (gmem && (gmemOff_ & (kGmemFetchNoBarrier | kGmemOrderAll))) encodeOptions.fbReadBarrier = false;
    if (gmem && (gmemOff_ & kGmemOrderAll)) encodeOptions.fbReadOrderAll = true;
    if (gmem && (gmemOff_ & kGmemHeavyBarrier)) encodeOptions.fbReadBarrierLight = false;
    // (the event alone by default -- run 001017, see kGmemFetchWait; metal_gmem_off 262144: the wait after it as before)
    if (gmem && !(gmemOff_ & kGmemFetchWait)) encodeOptions.fbReadBarrierNoWait = true;
    const bool afterFetch = joins && open_->lastFetched;
    // (a binned pass's draws are skipped by the tiles they miss: USE_VISIBILITY, which an override of 1 ignores)
    if (gmem && (options.gmemBinning || gmemBinning_) && queue_.binningOk() && options.gmemBinningStage < 3) encodeOptions.visCullUse = true;
    if (!render::encodeInPass(body, program, pass, d, *vsb, *fsb, vsProgram, fsProgram, table.gpuAddress(), table.contents(), &why, encodeOptions,
                              gmem ? &plan : nullptr, afterFetch, groupsBody)) {
        gmemClears_ = 0;
        // (the groups took this draw's keys, but its words are dropped: the next draw must not take them as loaded -- metal_prog_sticky)
        if (render::sw::progSticky && groupsBody != nullptr) groupsBody->forget();
        return refuseWork(why);
    }
    clk.skip();   // (encodeDraw counts its own phases)
    if (dual) {
        // the same draw for sysmem: its table the same words but for a fetch's descriptor, which reads memory there
        Piece sysTable = table;
        if (program.fs.fbRead && !piece(render::kTableBytes, &sysTable, &why, false)) {
            gmemClears_ = 0;
            if (groupsBody != nullptr) groupsBody->forget();
            return fail(std::string("no memory for the draw's table: ") + why);
        }
        render::Options sysOptions = encodeOptions;
        sysOptions.visCullUse = options.visCullUse;
        sysOptions.fbReadBarrier = options.fbReadBarrier;
        sysOptions.fbReadOrderAll = false;
        sysOptions.fbReadBarrierLight = options.fbReadBarrierLight;
        sysOptions.fbReadBarrierNoWait = options.fbReadBarrierNoWait;
        sysOptions.fbReadBarrierLean = encodeOptions.fbReadBarrierLean;
        if (!render::encodeInPass(bodySys, program, pass, d, *vsb, *fsb, vsProgram, fsProgram, sysTable.gpuAddress(), sysTable.contents(), &why,
                                  sysOptions, nullptr, joins && open_->lastFetched, groupsSys)) {
            gmemClears_ = 0;
            if (groupsBody != nullptr) groupsBody->forget();   // (the body's groups were written into a stream that is dropped)
            if (render::sw::progSticky && groupsSys != nullptr) groupsSys->forget();
            return refuseWork(why);
        }
    }
    clk.skip();   // (a dual pass's second encoding counted itself)
    if (!joins) {
        {
            const Texture* first = pass.color0 != nullptr ? pass.color0 : pass.depth;
            const size_t stamped = profiled_.size();
            stampStart(kPassDraw, first ? first->width() : 0, first ? first->height() : 0);
            if (profiled_.size() > stamped) {
                profiled_.back().tuneKey = tuneKey;
                {
                    // what the pass is: the target (format, size, level), its loads and stores, the depth, the samples, GMEM or sysmem
                    static const char* const la[] = {"dontcare", "load", "clear"};
                    static const char* const sa[] = {"discard", "store"};
                    std::string h = first != nullptr ? std::string(first->info().name) + " " + std::to_string(first->width()) + "x" + std::to_string(first->height()) : "no target";
                    if (pass.color0 != nullptr) {
                        h += std::string(" ") + la[uint32_t(pass.load) % 3] + "/" + sa[uint32_t(pass.store) % 2];
                        if (pass.color0->compressed()) h += " ubwc";
                    }
                    uint32_t extra = 0;
                    for (uint32_t m = 0; m + 1 < kMaxColorOutputs; m++) extra += pass.more[m].texture != nullptr;
                    if (extra != 0) h += " +" + std::to_string(extra) + " colours";
                    if (pass.depth != nullptr) h += std::string(" depth ") + la[uint32_t(pass.depthLoad) % 3] + "/" + sa[uint32_t(pass.depthStore) % 2];
                    if (pass.level != 0) h += " level " + std::to_string(pass.level);
                    h += gmem ? " GMEM" : " sysmem";
                    profiled_.back().head = h;
                }
                // (why not GMEM, pass by pass: the last reason alone named whichever pass came last, and the heavy
                // full-screen pass of SpringBoard's "home" stayed in sysmem without its reason ever being seen)
                if (!gmem) {
                    profiled_.back().sysmemWhy = !(options.gmem && gmem_) ? std::string("GMEM off (metal_gmem=1 turns it on)")
                                                 : tuneKey != 0           ? std::string("the queue measured such passes cheaper in sysmem")
                                                 : gmemWhy_.empty()       ? std::string("not said")
                                                                          : gmemWhy_;
                }
            }
        }
        open_ = takePass();
        open_->pass = pass;
        open_->options = options;
        open_->table = passTable.gpuAddress();
        if (dual) {
            appendDeduped(open_->sysStream, headSys, open_->regs);
            open_->headGmem.clear();   // (a copy: HEAD stays this buffer's, with its memory, for the next pass)
            open_->headGmem.append(head.words().data(), head.size());
        } else if (options.dedupRegs) {
            appendDeduped(stream_, head, open_->regs);
        } else {
            appendStream(stream_, head);
        }
        open_->dual = dual;
        open_->gmem = gmem;
        if (grouped) {
            // (the groups this draw's first encoding made, into the record they belong to: the shadows' places)
            (gmem ? open_->bodyGroups : open_->groups).swap(newBody_);
            groupsBody = gmem ? &open_->bodyGroups : &open_->groups;
            if (dual) {
                open_->groups.swap(newSys_);
                groupsSys = &open_->groups;
            }
        }
        open_->plan = plan;
        open_->clears = gmemClears_;
        // (pendingFillPass_ is read by this pass's head above before it is written here)
        if (deferred != 0) pendingFillPass_ = pass;
        pendingFill_ = deferred;
        memcpy(open_->clearWords, gmemClearWords_, sizeof open_->clearWords);
        gmemClears_ = 0;
        open_->kind = kind;
        open_->ordinal = ordinal;
        open_->originKind = originKind;
        open_->originOrdinal = originOrdinal;
        open_->originDead = originDead;
        // (what of its memoryless attachments a sysmem draw may read: valid before, cleared or zeroed by the head, or read by this first
        // draw all the same -- a format with no fill words, left as it was rather than a pass a draw)
        uint32_t cleared = 0;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) cleared |= (i == 0 ? pass.load : pass.more[i - 1].load) == LoadAction::kClear ? 1u << i : 0u;
        open_->mlDefined = (mlValidAtOpen | cleared | zeroFill | mlRead) & memoryless_;
        open_->zeroed = zeroFill;
        useAttachments(pass, gmem && !dual);
        counts_.passes++;
    }
    if (open_->gmem) {
        uint32_t a[4];
        if (render::drawArea(pass, d, a)) {
            open_->area[0] = std::min(open_->area[0], a[0]);
            open_->area[1] = std::min(open_->area[1], a[1]);
            open_->area[2] = std::max(open_->area[2], a[2]);
            open_->area[3] = std::max(open_->area[3], a[3]);
        }
        open_->written |= render::drawnAttachments(program, pass) & ~open_->plan.dead;   // (a dead one's writes dropped)
        for (uint32_t i = 0; i < kMaxTextureSlots && i < program.fs.k.numTextureSlots; i++) {
            if (program.fs.k.textures[i].fbTarget != 0) open_->read |= 1u << (program.fs.k.textures[i].fbTarget - 1u);
        }
    }
    // (a fetch of what a pass before this one, which this goes on over, had dead: that pass's like keeps it from now on -- ORIGIN above)
    if ((fetched & open_->originDead) != 0 && open_->originKind != 0) {
        queue_.noteRead(open_->originKind, open_->originOrdinal, fetched & open_->originDead);
        open_->originDead &= ~fetched;
    }
    open_->lastFetched = program.fs.fbRead != 0;
    open_->fetches += program.fs.fbRead != 0 ? 1 : 0;
    open_->mlDefined |= render::drawnAttachments(program, pass) & memoryless_;
    open_->sysWritten |= render::drawnAttachments(program, pass);
    open_->sysRead |= attachmentsRead(program, pass, fetched);
    open_->draws++;
    pm4::Stream& into = open_->gmem ? open_->bodies : stream_;
    // (each draw listed; a draw of a sysmem pass timed as well, one in tiles not: its tiles' draws interleave)
    const bool listed = profileDraws_ && drawsProfiled_.size() < kMaxProfiledDraws;
    const bool timed = listed && !open_->gmem;
    if (listed) {
        DrawTime dt{program.name != nullptr ? program.name : "?", 0};
        dt.name += " fs:" + std::to_string(program.fs.k.numWords) + "w v:" + std::to_string(d.vertexCount) + (program.blend.enabled ? " blend" : "");   // (which variant: one function's pipelines differ by their constants)
        // (and what its fragment stage samples: a draw's cost is mostly its texture reads, which the name does not tell)
        for (size_t i = 0; i < fsBindings.textures.size(); i++) {
            const Texture* t = fsBindings.textures[i];
            if (t == nullptr || ((fsBindings.nullMask >> i) & 1)) continue;
            dt.name += " " + std::to_string(i) + ":" + std::to_string(t->width()) + "x" + std::to_string(t->height()) + "/" + t->info().name +
                       (t->levels() > 1 ? "/" + std::to_string(t->levels()) + "levels" : std::string());
        }
        // ...and how: each sampler's first word (its filters, a6xx TEX_SAMP_0), in hex
        for (size_t i = 0; i < fsBindings.samplers.size(); i++) {
            const Sampler* sm = fsBindings.samplers[i];
            if (sm == nullptr) continue;
            char w[40];
            snprintf(w, sizeof w, " s%zu:%x", i, sm->words[0]);
            dt.name += w;
        }
        dt.pass = profiled_.empty() ? 0 : uint32_t(profiled_.size() - 1);
        render::drawArea(pass, d, dt.area);
        if (timed) dt.slot = int32_t(timedDraws_++);
        // (a draw in tiles timed inside one bin: its start in the bodies, its slot; the name says which bin at closePass)
        if (open_->gmem && binTime_ && timedDraws_ < kMaxProfiledDraws) {
            dt.slot = int32_t(timedDraws_++);
            open_->marks.emplace_back(uint32_t(into.size()), dt.slot);
            dt.name = "[bin] " + dt.name;
            binDraws_.push_back(drawsProfiled_.size());
        }
        drawsProfiled_.push_back(dt);
        if (timed) drawStamp(uint32_t(2 * dt.slot));
    }
    clk.mark(render::phase::kOpen);
    if (options.dedupRegs && open_->options.dedupRegs) {
        // the draw deduplicated (its groups' words are in it, where encodeDraw wrote them); a packet that made the deduplication
        // forget what the registers hold makes the groups forget theirs as well
        if (appendDeduped(into, body, open_->gmem ? open_->bodyRegs : open_->regs) && groupsBody != nullptr) groupsBody->forget();
        if (open_->dual) {
            if (appendDeduped(open_->sysStream, bodySys, open_->regs) && groupsSys != nullptr) groupsSys->forget();
        }
    } else {
        appendStream(into, body);
        if (open_->dual) appendStream(open_->sysStream, bodySys);
    }
    if (timed) drawStamp(uint32_t(2 * (timedDraws_ - 1) + 1));
    clk.mark(render::phase::kDedupe);
    counts_.draws++;
    if ((profile_ || tuning_) && !profiled_.empty()) {
        PassTime& pt = profiled_.back();
        pt.draws++;
        pt.maxFsWords = std::max(pt.maxFsWords, program.fs.k.numWords);
        pt.blended += program.blend.enabled ? 1 : 0;
        const char* const pn = program.name != nullptr ? program.name : "?";   // (not a string: a name past 15 bytes was an allocation a draw)
        bool found = false;
        for (auto& n : pt.names) {
            if (n.first == pn) { n.second++; found = true; break; }
        }
        if (!found && pt.names.size() < 6) pt.names.emplace_back(pn, 1);
        for (size_t i = 0; i < fsb->textures.size(); i++) {
            const Texture* t = fsb->textures[i];
            if (t == nullptr || ((fsb->nullMask >> i) & 1)) continue;
            pt.sampled++;
            pt.sampledPixels += uint64_t(t->width()) * t->height();
            if (uint64_t(t->width()) * t->height() > uint64_t(pt.maxSampledW) * pt.maxSampledH) { pt.maxSampledW = t->width(); pt.maxSampledH = t->height(); }
            if (t->levels() > 1) pt.sampledMips++;
        }
    }
    // a stage with device buffers may write them (ldib's table is stib's): its whole table is used for writing
    for (const auto& [b, writes] : {std::pair<const Bindings*, bool>{vsb, program.vs.k.numSsbos != 0}, {fsb, program.fs.k.numSsbos != 0}}) {
        for (const Binding& x : b->buffers) {
            if (x.buffer != nullptr) {
                use(*x.buffer, writes);
            }
        }
    }
    if (d.indexBuffer != nullptr) {
        use(*d.indexBuffer, false);
    }
    if (d.indirect != nullptr) {
        use(*d.indirect, false);
    }
    if (d.visibilityMode != 0 && d.visibility != nullptr) {
        use(*d.visibility, true);   // the result word is written; the command buffer keeps the buffer until it is
    }
    // both stages' sampled textures: read, and alive until the GPU is done (the descriptors in the table point at them)
    // (written when the stage stores through it as an image)
    for (const auto& [b, k] : {std::pair<const Bindings*, const Kernel*>{vsb, &program.vs.k}, {fsb, &program.fs.k}}) {
        for (size_t i = 0; i < b->textures.size(); i++) {
            const Texture* t = b->textures[i];
            if (t != nullptr) {
                use(*t->buffer(), i < kMaxTextureSlots && k->textures[i].kind == kTexImage && k->textures[i].write);
                keep(t->buffer());
            }
        }
    }
    clk.mark(render::phase::kTail);
    if (clk.active) render::phase::draws++;
    return true;
}

bool CommandBuffer::blit(const Texture& src, uint32_t srcLevel, render::BlitRect s, const Texture& dst, uint32_t dstLevel, render::BlitRect d, bool linear,
                         const render::Options& options) {
    // A compressed texture's rows are its truth (Texture::staging): a copy reads them and writes them, and a draw that
    // samples it after one wrote copies them into the compressed layout first (freshen)
    if (src.staging() != nullptr || dst.staging() != nullptr) {
        const bool ok = blitInto(src.staging() != nullptr ? *src.staging() : src, srcLevel, s, dst.staging() != nullptr ? *dst.staging() : dst, dstLevel, d,
                                 linear, options);
        if (ok && dst.staging() != nullptr) dst.markStale();
        return ok;
    }
    return blitInto(src, srcLevel, s, dst, dstLevel, d, linear, options);
}

bool CommandBuffer::resolve(const Texture& from, const Texture& to, uint32_t toLevel) {
    if (status_ > kEnqueued) return fail("resolve after commit");
    if (gmemMsaa_ && open_ != nullptr && from.samples() > 1) {
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            if (render::attachmentOf(open_->pass, i).texture != &from || ((open_->resolves >> i) & 1)) continue;
            // (the pass stays open for its tiles to do it: closePass; no draw joins it after this)
            open_->resolves |= 1u << i;
            open_->resolveTo[i] = &to;
            open_->resolveLevel[i] = toLevel;
            open_->sealed = true;
            return true;
        }
    }
    const render::BlitRect all{0, 0, from.width(), from.height()};
    return blit(from, 0, all, to, toLevel, all, false);
}

// the textures' compressed copies in, for a draw or a dispatch about to sample them (Texture::staging): each one whose
// rows changed since the last copy, by the 2D engine, in a pass of its own before the work's
bool CommandBuffer::freshen(const Bindings& b, const render::Options& options) {
    for (const Texture* t : b.textures) {
        if (t == nullptr || t->staging() == nullptr || !t->takeStale()) continue;
        const render::BlitRect all{0, 0, t->width(), t->height()};
        // (the copy closes the open pass in the middle of its encoder: what it drew into a DontCare or memoryless attachment is
        // stored, as for a split, since the pass that goes on draws over it -- it was dropped, and the next pass Loaded stale memory)
        if (open_ != nullptr) open_->goesOn = true;
        if (!blitInto(*t->staging(), 0, all, *t, 0, all, false, options)) {
            t->markStale();
            return false;
        }
    }
    return true;
}

bool CommandBuffer::blitInto(const Texture& src, uint32_t srcLevel, render::BlitRect s, const Texture& dst, uint32_t dstLevel, render::BlitRect d, bool linear,
                             const render::Options& options) {
    if (status_ > kEnqueued) {
        return fail("blit after commit");
    }
    closePass();   // the copy reads what the draws before it wrote: their pass's tail first
    std::string why;
    // A copy of a level onto itself. Metal leaves it to the GPU, and an Apple GPU does it -- VectorKit (MapKit's snapshot
    // service) copies its glyph textures onto themselves, in place and shifted by part of their width. The rectangle onto
    // itself is nothing to do; overlapping ones go through a texture of their own, so the result is that of a memmove.
    if (&src == &dst && srcLevel == dstLevel && s.x < d.x + d.w && d.x < s.x + s.w && s.y < d.y + d.h && d.y < s.y + s.h) {
        const TextureLevel L = src.level(srcLevel);
        if (uint64_t(s.x) + s.w > L.width || uint64_t(s.y) + s.h > L.height || uint64_t(d.x) + d.w > L.width || uint64_t(d.y) + d.h > L.height) {
            return fail("a copy within one level whose rectangles fall outside it");
        }
        if (s.x == d.x && s.y == d.y && s.w == d.w && s.h == d.h) {
            return true;
        }
        TextureDesc between;
        between.format = src.format();
        between.width = s.w;
        between.height = s.h;
        std::shared_ptr<Texture> t = Texture::make(queue_.gpu(), between, &why);
        if (t == nullptr) {
            return fail("no texture to copy an overlapping rectangle through: " + why);
        }
        keep(t->buffer());
        return blit(src, srcLevel, s, *t, 0, render::BlitRect{0, 0, s.w, s.h}, false, options) &&
               blit(*t, 0, render::BlitRect{0, 0, s.w, s.h}, dst, dstLevel, d, linear, options);
    }
    Piece table;
    if (!piece(render::kTableBytes, &table, &why)) {
        return fail(std::string("no memory for the copy's table: ") + why);
    }
    pm4::Stream added;
    if (!render::encodeBlit(added, src, srcLevel, s, dst, dstLevel, d, linear, table.gpuAddress(), table.contents(), &why, options)) {
        return refuseWork(why);
    }
    counts_.copies++;
    stampStart(kPassCopy, d.w, d.h);
    appendStream(stream_, added);
    stampEnd();
    use(*src.buffer(), false);
    use(*dst.buffer(), true);
    keep(src.buffer());
    keep(dst.buffer());
    return true;
}

bool CommandBuffer::generateMipmaps(const Texture& t, const render::Options& options) {
    if (t.levels() > 1) t.markMipsGenerated();
    // an array's or a cube's levels are every layer's: level by level, slice by slice, each (level, slice) the one-level
    // 2D view of it -- the blit addresses a level of slice 0 only
    const bool layered = t.type() == TextureType::k2DArray || t.type() == TextureType::kCube || t.type() == TextureType::kCubeArray;
    if (layered && t.depth() > 1 && t.levels() > 1) {
        std::shared_ptr<Texture> self = Texture::byResourceId(t.resourceId());
        if (self == nullptr) return fail("generateMipmaps of a texture the registry does not know");
        for (uint32_t z = 0; z < t.depth(); z++) {
            for (uint32_t l = 1; l < t.levels(); l++) {
                std::string why;
                std::shared_ptr<Texture> a = Texture::view(self, t.format(), TextureType::k2D, l - 1, 1, z, 1, &why);
                std::shared_ptr<Texture> b = a != nullptr ? Texture::view(self, t.format(), TextureType::k2D, l, 1, z, 1, &why) : nullptr;
                if (b == nullptr) return fail("generateMipmaps of slice " + std::to_string(z) + ": " + why);
                keepAlive(a);
                keepAlive(b);
                if (!blit(*a, 0, render::BlitRect{0, 0, a->width(), a->height()}, *b, 0, render::BlitRect{0, 0, b->width(), b->height()}, true, options)) {
                    return false;
                }
            }
        }
        return true;
    }
    for (uint32_t l = 1; l < t.levels(); l++) {
        const TextureLevel a = t.level(l - 1), b = t.level(l);
        if (!blit(t, l - 1, render::BlitRect{0, 0, a.width, a.height}, t, l, render::BlitRect{0, 0, b.width, b.height}, true, options)) {
            return false;
        }
    }
    return true;
}

// every attachment of a pass, used for writing and kept until completion
void CommandBuffer::useAttachments(const RenderPass& pass, bool gmemOnly) {
    // (a memoryless attachment of a pass the tiles alone draw has no memory to use or keep)
    auto unbound = [&](const Texture* t) { return gmemOnly && t->memoryless() && !t->hasBacking(); };
    for (const Texture* t : {pass.color0, pass.depth}) {
        if (t == nullptr || unbound(t)) continue;
        use(*t->buffer(), true);
        keep(t->buffer());
    }
    for (const ColorAttachment& a : pass.more) {
        if (a.texture == nullptr || unbound(a.texture)) continue;
        use(*a.texture->buffer(), true);
        keep(a.texture->buffer());
    }
}

// the open pass's tail: what puts its colour and depth in memory, before anything else is recorded or the buffer runs
bool CommandBuffer::append(CommandBuffer& other) {
    if (status_ > kEnqueued || other.status_ > kEnqueued) {
        return fail("append after commit");
    }
    if (!other.error_.empty()) {
        return fail(other.error_);
    }
    closePass();         // each pass ends in its own stream: nothing of this one's continues into the other's
    other.closePass();
    appendStream(stream_, other.stream_);
    other.stream_ = pm4::Stream{};
    uses_.insert(uses_.end(), other.uses_.begin(), other.uses_.end());
    kept_.insert(kept_.end(), other.kept_.begin(), other.kept_.end());
    keptAny_.insert(keptAny_.end(), other.keptAny_.begin(), other.keptAny_.end());
    other.uses_.clear();
    other.kept_.clear();
    other.keptAny_.clear();
    other.forgetRecent();
    counts_.passes += other.counts_.passes;
    counts_.draws += other.counts_.draws;
    counts_.dispatches += other.counts_.dispatches;
    counts_.copies += other.counts_.copies;
    counts_.clears += other.counts_.clears;
    counts_.gmemPasses += other.counts_.gmemPasses;
    counts_.binnedPasses += other.counts_.binnedPasses;
    counts_.tiles += other.counts_.tiles;
    other.counts_ = Counts{};
    return true;
}

void CommandBuffer::closePass() {
    if (open_ == nullptr) {
        return;
    }
    const uint32_t weight = gmemWeight(open_->draws, open_->fetches);
    if (open_->kind != 0) queue_.noteDraws(open_->kind, open_->ordinal, weight);
    // what it touched, for its like's GMEM next time (gmemPlan's LIKELY): known of a pass drawn for tiles, either way
    if (open_->kind != 0 && open_->gmem) {
        queue_.noteTouched(open_->kind, open_->ordinal, open_->written | open_->read | (gmemClear2d_ ? 0u : open_->clears) | open_->missed);
    }
    if (open_->kind != 0 && open_->read != 0) queue_.noteRead(open_->kind, open_->ordinal, open_->read);   // (a pass gone to sysmem too: it read what it read)
    if (open_->dual) {
        // recorded both ways: tiles for a pass of enough draws (gmemWeight), else the sysmem words, head and all
        if (weight >= gmemMinDraws_) {
            appendStream(stream_, open_->headGmem);
        } else {
            appendStream(stream_, open_->sysStream);
            open_->gmem = false;
            pendingFill_ = 0;   // (its head did every Clear)
            if ((profile_ || tuning_) && !profiled_.empty()) {
                profiled_.back().sysmemWhy = std::to_string(open_->draws) + " draws" +
                                             (open_->fetches ? " (" + std::to_string(open_->fetches) + " fetching, weighing " + std::to_string(weight) + ")" : "") +
                                             ", fewer than metal_gmem_draws=" + std::to_string(gmemMinDraws_);
            }
        }
        open_->dual = false;
    }
    if (open_->gmem && open_->bodies.size() != 0) {
        Piece ib;
        std::string why;
        const std::vector<uint32_t>& w = open_->bodies.words();
        if (!piece(4 * w.size(), &ib, &why, false)) {
            // (the draws were encoded for tiles: they cannot run in sysmem instead)
            retirePass();
            fail(std::string("no memory for a GMEM pass's draws: ") + why);
            return;
        }
        std::memcpy(ib.contents(), w.data(), 4 * w.size());
        // The tiles over the render area alone, and of the attachments only those the draws touch: one they neither
        // write nor read keeps its memory as it is. A touched one is loaded unless its load action is DontCare and the
        // area's granules stay above its last row (below it the store would put back what it never loaded into the
        // rows of the next layer or level; CoreAnimation's second screen, DontCare, is 2436 rows, a multiple of 4).
        render::GmemPlan plan = open_->plan;
        const auto [W, H] = render::windowOf(open_->pass);
        // (a Clear in the tiles clears what they cover: a pass that clears so is tiled over the whole window, as the
        // fill it stands in for covers it -- over the draws' area alone the rest kept its old pixels, probe "a Clear in
        // the tiles": 1224468 of them)
        // (and of GMEM only the attachments the tiles touch take a share: CoreAnimation's passes after its main one keep
        // the RGBA16Float screen and the path mask attached and draw into the first screen alone, in 56 bins where 14 do)
        const uint32_t touched = (gmemOff_ & kGmemEveryAttachment) ? ~0u : (open_->written | open_->read | open_->clears);
        const bool shared = !(gmemOff_ & kGmemNoShare) && render::gmemShare(&plan, touched);
        // (nor over the draws' area alone for a pass that resolves: Metal resolves the whole attachment, and a tile not run resolves nothing)
        if (open_->area[0] <= open_->area[2] && open_->area[1] <= open_->area[3] && !(gmemOff_ & kGmemWholeArea) && open_->clears == 0 && open_->resolves == 0) {
            render::gmemTiles(&plan, open_->area);
        } else if (shared) {
            const uint32_t whole[4] = {0, 0, W - 1, H - 1};
            render::gmemTiles(&plan, whole);
        }
        // (past the right edge the granules land in the row's own padding, which gmemPlan saw the pitch hold; only the
        // rows past the bottom may be another layer's or level's)
        const bool inside = render::alignUp(plan.area[3] + 1, a6xx::kGmemAlignH) <= H;
        uint32_t load = 0, store = 0;
        render::TileResolve tileResolve;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            const Texture* t = i == 0 ? open_->pass.color0 : open_->pass.more[i - 1].texture;
            const bool every = (gmemOff_ & kGmemEveryAttachment) != 0;
            const bool cleared = (open_->clears >> i) & 1;   // (cleared in the tiles: stored though no draw wrote it)
            if (t == nullptr || (!every && !cleared && (((open_->written | open_->read) >> i) & 1) == 0)) continue;
            const LoadAction la = i == 0 ? open_->pass.load : open_->pass.more[i - 1].load;
            const StoreAction sa = i == 0 ? open_->pass.store : open_->pass.more[i - 1].store;
            if (!cleared && (every || !(la == LoadAction::kDontCare && inside))) load |= 1u << i;
            if ((every || cleared || ((open_->written >> i) & 1)) && ((sa != StoreAction::kDontCare && !t->memoryless()) || open_->goesOn || (t->memoryless() && (gmemOff_ & kGmemMemorylessReal)))) store |= 1u << i;
            // A resolve of this attachment: by the tiles where the event blit can (the samples then go no further than the bin),
            // else the 2D engine's after the pass, which reads the samples from memory: stored whatever the store action says
            if ((open_->resolves >> i) & 1) {
                if (render::tileResolveFits(open_->pass, i, *open_->resolveTo[i], open_->resolveLevel[i]) && plan.bpp[i] != 0 && ((plan.unplanned >> i) & 1) == 0) {
                    tileResolve.mask |= 1u << i;
                    tileResolve.to[i] = open_->resolveTo[i];
                    tileResolve.level[i] = open_->resolveLevel[i];
                } else {
                    store |= 1u << i;
                }
            }
        }
        // A memoryless attachment is neither stored nor loaded by tiles that have no pixels of it in memory: it is stored only for the
        // draws that go on after a split (they read memory) -- the scratch bound for that now -- and loaded only when something wrote its
        // scratch before (Texture::memoryValid). A pass that keeps one in its tiles alone makes no scratch and moves no bytes for it.
        const uint32_t validBefore = memorylessValid(open_->pass);   // (for metal_mltrace: what the load could read, before this pass's store)
        {
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                const Texture* t = i == 0 ? open_->pass.color0 : open_->pass.more[i - 1].texture;
                if (t == nullptr || !t->memoryless()) continue;
                if (((load >> i) & 1) != 0 && !t->memoryValid()) load &= ~(1u << i);
                if ((((load | store) >> i) & 1) != 0) {
                    std::string why;
                    if (!t->tryBindScratch(&why)) {
                        // (the split's store has nowhere to go: the draws were encoded for tiles and cannot be kept)
                        retirePass();
                        fail("no memory for a memoryless attachment's scratch: " + why);
                        return;
                    }
                    use(*t->buffer(), true);
                    keep(t->buffer());
                    if ((store >> i) & 1) t->setMemoryValid();
                } else if (!t->hasBacking()) {
                    Texture::noteGmemOnly(uint64_t(plan.area[2] - plan.area[0] + 1) * (plan.area[3] - plan.area[1] + 1) * t->info().bytesPerPixel, t->backingBytes());
                }
            }
        }
        traceMemoryless(open_->dual ? "tiles (dual)" : "tiles", open_->pass, &plan, open_->written, open_->read, load, store, open_->goesOn, open_->draws, open_->fetches,
                        validBefore);
        open_->resolveTile = tileResolve.mask;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            if (!((tileResolve.mask >> i) & 1)) continue;
            use(*tileResolve.to[i]->buffer(), true);
            keep(tileResolve.to[i]->buffer());
            counts_.tileResolves++;
        }
        // Binned only with the grid's corner at the window's: the hardware bins the binning pass's primitives on a grid from
        // the window's corner, and a pass tiled over its render area alone (gmemTiles: the corner at the area's, aligned
        // down) would give each tile the visibility of a bin somewhere else on the screen -- on the phone the low-battery
        // alert left out of most frames while a finger moved on it. Such a pass draws every draw in its few tiles: its
        // draws' USE_VISIBILITY is ignored under CP_SET_VISIBILITY_OVERRIDE 1.
        uint64_t vsc = 0;
        // (with metal_gmem_binning=2 such a pass is laid on the window's grid instead: gmemAlignToBins)
        const bool binning = (open_->options.gmemBinning || gmemBinning_) && queue_.binningOk();
        const bool corners = open_->options.gmemBinCorners || gmemBinCorners_;
        if (binning && (plan.x0 != 0 || plan.y0 != 0) && corners) render::gmemAlignToBins(&plan);
        if (binning && plan.x0 % plan.binW == 0 && plan.y0 % plan.binH == 0 && (corners || (plan.x0 == 0 && plan.y0 == 0))) {
            std::shared_ptr<Buffer> v = queue_.vscBuffer(&why);
            if (v == nullptr) {
                retirePass();
                fail(std::string("no memory for the visibility streams: ") + why);
                return;
            }
            use(*v, true);
            keep(v);
            vsc = v->gpuAddress();
        }
        pm4::Stream tiles;
        // (the draws as IB2s of whole packets that IB_SIZE's 20 bits can count: a pass of some thousands of draws is more
        // than 2^20 words, which one IB2 ran modulo 2^20)
        std::vector<std::pair<uint64_t, uint32_t>> bodies;
        for (const auto& [first, words] : pm4::ibRuns(w)) bodies.emplace_back(ib.gpuAddress() + 4ull * first, words);
        render::BinTiming timing;
        if (!open_->marks.empty()) ensureDrawStamps();
        if (!open_->marks.empty() && drawStamps_ != nullptr) {
            timing.stamps = drawStamps_->gpuAddress();
            timing.tile = (plan.rows / 2) * plan.cols + plan.cols / 2;
            use(*drawStamps_, true);
            auto runsOf = [&](uint32_t from, uint32_t to) {
                std::vector<std::pair<uint64_t, uint32_t>> out;
                const std::vector<uint32_t> part(w.begin() + from, w.begin() + to);
                for (const auto& [first, words] : pm4::ibRuns(part)) out.emplace_back(ib.gpuAddress() + 4ull * (from + first), words);
                return out;
            };
            const auto& m = open_->marks;
            timing.prefix = runsOf(0, m[0].first);
            for (size_t i = 0; i < m.size(); i++) {
                const uint32_t to = i + 1 < m.size() ? m[i + 1].first : uint32_t(w.size());
                timing.draws.push_back({m[i].second, runsOf(m[i].first, to)});
            }
            // (which bin, in the draws' names: the tile of the plan, of its tiles)
            for (size_t k = binDraws_.size(); k-- > 0 && binDraws_[k] != ~size_t(0);) {
                std::string& n = drawsProfiled_[binDraws_[k]].name;
                if (n.compare(0, 6, "[bin] ") == 0) n = "[bin " + std::to_string(timing.tile) + "/" + std::to_string(plan.tiles()) + "] " + n.substr(6);
                binDraws_[k] = ~size_t(0);
            }
        }
        render::Options gmemOptions = open_->options;
        gmemOptions.gmemSkipEmpty = gmemOptions.gmemSkipEmpty || gmemSkipEmpty_;
        if (!condDrawsOn() || (gmemOff_ & kGmemUncondDraws)) gmemOptions.gmemCondDraws = false;
        {
            Texture::Unbacked noMemory;
            struct SinkHold {
                CommandBuffer* cb;
                ~SinkHold() {
                    for (const std::shared_ptr<Buffer>& s : Texture::takeSinks()) {
                        cb->use(*s, true);
                        cb->keep(s);
                    }
                }
            } sinkHold{this};   // (the address of a memoryless attachment the tiles neither load nor store: none, not a scratch made for it)
            render::encodeGmem(tiles, open_->pass, plan, bodies, open_->table, gmemOptions, load, store, open_->read != 0,
                               open_->clears, open_->clearWords, vsc, timing.tile != ~0u ? &timing : nullptr, tileResolve.mask != 0 ? &tileResolve : nullptr);
        }
        {
            // what the tiles load and store, in bytes (a whole tile grid's area: the bins' granules), and what a split pass stores
            // for the draws that follow it
            const uint64_t px = uint64_t(plan.area[2] - plan.area[0] + 1) * (plan.area[3] - plan.area[1] + 1);
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                const Texture* t = i == 0 ? open_->pass.color0 : open_->pass.more[i - 1].texture;
                if (t == nullptr) continue;
                const uint64_t b = px * t->info().bytesPerPixel * t->samples();
                if ((load >> i) & 1) counts_.gmemLoadBytes += b;
                if ((store >> i) & 1) {
                    counts_.gmemStoreBytes += b;
                    if (open_->goesOn) counts_.splitStoreBytes += b;
                }
            }
            if (open_->goesOn) counts_.splitPasses++;
        }
        appendStream(stream_, tiles);
        counts_.gmemPasses++;
        if (open_->pass.color0->samples() > 1) counts_.msaaPasses++;
        if (vsc != 0) counts_.binnedPasses++;
        counts_.tiles += plan.tiles();
        if ((profile_ || tuning_) && !profiled_.empty()) {
            profiled_.back().tiles = plan.tiles();
            uint8_t attached = 0;
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) attached |= (i == 0 ? open_->pass.color0 : open_->pass.more[i - 1].texture) != nullptr ? 1u << i : 0u;
            profiled_.back().attached = attached;
            profiled_.back().touched = uint8_t(open_->written | open_->read);
        }
    }
    pm4::Stream& tail = closeTail_;   // (the buffer's own, kept)
    tail.clear();
    {
        Texture::Unbacked noMemory;
        render::encodeEnd(tail, open_->pass, open_->table, open_->options);
        for (const std::shared_ptr<Buffer>& s : Texture::takeSinks()) {
            use(*s, true);
            keep(s);
        }
    }
    if (!open_->gmem) {
        // (written and read here: what the draws drew into and read by a fetch, blending or a partial write mask, whichever way recorded)
        traceMemoryless("sysmem", open_->pass, nullptr, open_->sysWritten, open_->sysRead, 0, 0, open_->goesOn, open_->draws, open_->fetches,
                        memorylessValid(open_->pass), open_->zeroed);
        // (drawn in sysmem, or recorded both ways and taken as sysmem: the pixels are in memory now, which a pass that loads them reads --
        // those the pass put there: one no draw wrote, nor its head cleared, holds what it held, and a pass that reads it zeroes it first)
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            const Texture* t = i == 0 ? open_->pass.color0 : open_->pass.more[i - 1].texture;
            if (t != nullptr && t->memoryless() && ((open_->mlDefined >> i) & 1) != 0) t->setMemoryValid();
        }
    }
    appendStream(stream_, tail);
    stampEnd();
    passEnds_.push_back(PassEnd{uint32_t(stream_.words().size()), counts_.draws});
    // (the resolves the tiles did not do, for the 2D engine after the pass: taken before the record goes)
    struct Late { const Texture* from; const Texture* to; uint32_t fromLevel, toLevel; };
    std::vector<Late> late;
    for (uint32_t i = 0; i < kMaxColorOutputs && open_->resolves != 0; i++) {
        if (!((open_->resolves & ~open_->resolveTile) >> i & 1)) continue;
        late.push_back({render::attachmentOf(open_->pass, i).texture, open_->resolveTo[i], render::attachmentOf(open_->pass, i).level, open_->resolveLevel[i]});
    }
    retirePass();
    if (overlapDraws_ != 0) queue_.submitEarly(*this);   // (metal_overlap)
    for (const Late& l : late) {
        const render::BlitRect all{0, 0, l.from->width(), l.from->height()};
        counts_.resolveBlits++;
        if (!blit(*l.from, l.fromLevel, all, *l.to, l.toLevel, all, false)) return;
    }
}

std::unique_ptr<CommandBuffer::OpenPass> CommandBuffer::takePass() {
    if (sparePass_ != nullptr) return std::move(sparePass_);
    if (std::unique_ptr<OpenPass> p = queue_.takeSparePass()) return p;   // (one a committed buffer left)
    return std::make_unique<OpenPass>();
}

// the closed pass's record back to what a new one is, but for the memory of its streams and shadows (takePass)
void CommandBuffer::retirePass() {
    if (open_ == nullptr) return;
    OpenPass& p = *open_;
    pm4::Stream bodies = std::move(p.bodies), sys = std::move(p.sysStream), head = std::move(p.headGmem);
    RegShadow regs = std::move(p.regs), bodyRegs = std::move(p.bodyRegs);
    render::GroupCache groups, bodyGroups;
    groups.swap(p.groups);
    bodyGroups.swap(p.bodyGroups);
    p = OpenPass{};
    bodies.clear();
    sys.clear();
    head.clear();
    regs.clear();
    bodyRegs.clear();
    groups.reset();
    bodyGroups.reset();
    p.groups.swap(groups);
    p.bodyGroups.swap(bodyGroups);
    p.bodies = std::move(bodies);
    p.sysStream = std::move(sys);
    p.headGmem = std::move(head);
    p.regs = std::move(regs);
    p.bodyRegs = std::move(bodyRegs);
    sparePass_ = std::move(open_);
}

bool CommandBuffer::clear(const RenderPass& pass, const render::Options& options) {
    if (status_ > kEnqueued) {
        return fail("clear after commit");
    }
    closePass();
    std::string why;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {   // (a memoryless attachment is cleared in its scratch)
        const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
        if (t != nullptr && !t->tryBindScratch(&why)) return fail("no memory for a memoryless attachment's scratch: " + why);
    }
    Piece table;
    if (!piece(render::kTableBytes, &table, &why)) {
        return fail(std::string("no memory for the pass's table: ") + why);
    }
    pm4::Stream added;
    if (!render::encodeClear(added, pass, table.gpuAddress(), table.contents(), &why, options)) {
        return refuseWork(why);
    }
    counts_.clears++;
    {
        const Texture* first = pass.color0 != nullptr ? pass.color0 : pass.depth;
        stampStart(kPassClear, first ? first->width() : 0, first ? first->height() : 0);
    }
    appendStream(stream_, added);
    stampEnd();
    useAttachments(pass);
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {   // (a cleared memoryless attachment holds its clear in the scratch it was bound)
        const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
        if (t != nullptr && t->memoryless()) t->setMemoryValid();
    }
    return true;
}

void setMemorylessTrace(unsigned lines) { gMemorylessTrace.store(lines); }

}  // namespace hakios::metal
