// Differential harness runtime, shared by BOTH sides (tools/diff/README.md): the case file (what the inputs are), the four
// lanes of a quad (derivatives across them), texture sampling, and the output lines the comparison reads. What the two
// sides do not share is the shader: the reference runs Apple's specialised AIR through LLVM, diffnir runs our front end's NIR.
//
// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace rt {

// A sampler (Metal's MTLSamplerDescriptor / a constexpr sampler's word), by AIR's numbering: address 0 clamp_to_zero,
// 1 clamp_to_edge, 2 repeat, 3 mirrored_repeat, 4 clamp_to_border; filter 0 nearest, 1 linear; mip 0 none, 1 nearest, 2 linear
struct Sampler {
    uint32_t magic = 0x534d504c;
    int addr[3] = {1, 1, 1};
    int mag = 0, min = 0, mip = 0;
    bool pixel = false;      // coord::pixel
    unsigned compare = 0;
    float lodMin = 0, lodMax = 65504;
    int border = 0;          // 0 transparent black, 1 opaque black, 2 opaque white
};
// the 64-bit constexpr sampler word of an AIR module (nir_air.h documents the layout)
Sampler decodeSamplerWord(uint64_t w);

struct Texture {
    int w = 0, h = 0, levels = 1;
    std::vector<std::vector<float>> lev;   // per level w*h*4 floats, already quantised to the format
    int width(int l) const { int v = w >> l; return v ? v : 1; }
    int height(int l) const { int v = h >> l; return v ? v : 1; }
};

// a value over the pixel grid: affine (base + gx*(x+.5) + gy*(y+.5)), flat, or per pixel random in [lo,hi)
struct Var {
    enum Kind { Affine, Flat, Rand } kind = Flat;
    float base[4] = {0, 0, 0, 0}, gx[4] = {0, 0, 0, 0}, gy[4] = {0, 0, 0, 0};
    uint32_t seed = 1;
    float lo = 0, hi = 1;
    bool isInt = false;                    // base holds raw 32-bit patterns (flat integer varyings)
    void at(int x, int y, float out[4]) const;
};

struct Constant { unsigned index; uint32_t w[4]; int nwords; };
// (bytes is padded with zeros past `size`: the reference reads memory, ours is bounds-checked, and both see zeros there)
struct Buffer { std::vector<uint8_t> bytes; size_t size = 0; };

struct Case {
    int W = 2, H = 2, ox = 0, oy = 0;      // the pixel grid: W x H pixels from (ox, oy); both even for whole quads
    float z = 0.5f, invw = 1.0f;           // gl_FragCoord.z and .w
    bool frontFacing = true;
    bool coarse = false;                   // derivatives: coarse (one per quad) rather than fine (per pair)
    std::vector<Constant> consts;
    std::map<std::string, Var> vars;       // varyings by AIR name / [[user]] name, "position" aside
    std::map<int, Buffer> buffers;         // by [[buffer(n)]]
    std::map<int, Texture> textures;       // by [[texture(n)]]
    std::map<int, Sampler> samplers;       // by [[sampler(n)]]
    std::map<int, Var> rts;                // current contents of a render target, for [[color(n)]] reads
    std::vector<unsigned> vids;            // vertex stage: the vertex ids to run (one lane each)
    unsigned iid = 0;
    const Texture* nullTexture = nullptr;
    Texture nullTex;
    std::string name;
};
bool loadCase(const char* path, Case* c, std::string* err);

// -- lanes: the four invocations of a quad, run as coroutines so a derivative or an implicit-lod sample sees its neighbours
typedef void (*LaneFn)(int lane, void* user);
// Runs fn for lanes 0..3 (x = lane & 1, y = lane >> 1); returns when all have returned.
void runQuad(LaneFn fn, void* user);
int laneId();
// each lane gives vec4 `mine`; when every lane that has not finished has called, `all` is every lane's value
void quadExchange(const float mine[4], float all[4][4]);
// derivative of a lane's value: axis 0 dx, 1 dy; coarse as the quad's top row/left column
float derivative(int axis, bool coarse, float mine);

// -- textures
// mode: 0 implicit lod (+bias), 1 explicit level, 2 gradients (dx, dy given, texel-independent: in coordinate units)
void sample(const Texture* t, const void* smp, const float coord[2], const int off[2], int mode, float lodArg, float minLod,
            const float gradX[2], const float gradY[2], float out[4]);
void texel(const Texture* t, int x, int y, int level, float out[4]);   // read: no filtering, out of range gives 0

float halfRound(float f);   // through IEEE half

// -- output: one line per fact, the same text from both sides
void emit(int x, int y, const char* name, int n, bool half, const float* v);
void emitDiscard(int x, int y);
void flushEmit();

}  // namespace rt

// the C ABI the generated reference programs call (diffref.py)
extern "C" {
void* rt_case_load(const char* path);
void rt_run_grid(void* c, void (*lane)(void* ctx, int x, int y, int lane, void* user), void* user);
}
