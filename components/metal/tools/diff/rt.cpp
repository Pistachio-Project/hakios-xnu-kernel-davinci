// Differential harness runtime (rt.hpp).
// SPDX-License-Identifier: MIT
#include "rt.hpp"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>

#include <algorithm>
#include <fstream>
#include <sstream>

namespace rt {

// ---------------------------------------------------------------------------------------------------------------- numbers
float halfRound(float f) { return float(_Float16(f)); }

static uint32_t hash32(uint32_t a, uint32_t b = 0, uint32_t c = 0, uint32_t d = 0) {
    uint32_t h = a * 0x9e3779b1u ^ (b + 0x7f4a7c15u) * 0x85ebca6bu ^ (c + 0x165667b1u) * 0xc2b2ae35u ^ (d + 0x27d4eb2fu) * 0x9e3779b1u;
    h ^= h >> 15; h *= 0x2c1b3c6du; h ^= h >> 12; h *= 0x297a2d39u; h ^= h >> 15;
    return h;
}
static float unit(uint32_t h) { return float(h >> 8) / 16777216.0f; }

void Var::at(int x, int y, float out[4]) const {
    for (int c = 0; c < 4; c++) {
        switch (kind) {
        case Affine: out[c] = base[c] + gx[c] * (float(x) + 0.5f) + gy[c] * (float(y) + 0.5f); break;
        case Flat: out[c] = base[c]; break;
        case Rand: out[c] = lo + (hi - lo) * unit(hash32(seed, uint32_t(x), uint32_t(y), uint32_t(c))); break;
        }
    }
}

Sampler decodeSamplerWord(uint64_t w) {
    // the field positions of nir_air.h (AIRSamplerStateEncoder::encode), decoded here independently of the front end's own
    auto F = [&](int lo, int n) { return unsigned((w >> lo) & ((1ull << n) - 1)); };
    Sampler s;
    for (int i = 0; i < 3; i++) s.addr[i] = int(F(i * 3, 3));
    s.mag = int(F(9, 2)); s.min = int(F(11, 2)); s.mip = int(F(13, 2));
    s.pixel = F(15, 1) != 0;
    s.compare = F(16, 4);
    uint16_t lo = uint16_t(F(24, 16)), hi = uint16_t(F(40, 16));
    uint16_t hb[2] = {lo, hi};
    float v[2];
    for (int i = 0; i < 2; i++) {
        _Float16 h; memcpy(&h, &hb[i], 2); v[i] = float(h);
    }
    s.lodMin = v[0]; s.lodMax = v[1];
    s.border = int(F(56, 2));
    return s;
}

// ---------------------------------------------------------------------------------------------------------------- case file
static std::vector<std::string> split(const std::string& l) {
    std::vector<std::string> t; std::istringstream is(l); std::string s;
    while (is >> s) t.push_back(s);
    return t;
}
static uint32_t U(const std::string& s) { return uint32_t(strtoull(s.c_str(), nullptr, 0)); }
static float Fl(const std::string& s) {
    if (s.size() > 2 && s[0] == '0' && s[1] == 'f') return [&] { uint32_t b = uint32_t(strtoul(s.c_str() + 2, nullptr, 16)); float f; memcpy(&f, &b, 4); return f; }();
    return strtof(s.c_str(), nullptr);
}

static bool parseVar(const std::vector<std::string>& t, size_t i, Var* v, std::string* err) {
    if (i >= t.size()) { *err = "var: kind missing"; return false; }
    const std::string& k = t[i++];
    auto num = [&](float* d, int n) { for (int c = 0; c < n; c++) d[c] = i < t.size() ? Fl(t[i++]) : 0.0f; };
    if (k == "affine") { v->kind = Var::Affine; num(v->base, 4); num(v->gx, 4); num(v->gy, 4); }
    else if (k == "flat") { v->kind = Var::Flat; num(v->base, 4); }
    else if (k == "int") {
        v->kind = Var::Flat; v->isInt = true;
        for (int c = 0; c < 4; c++) { uint32_t b = i < t.size() ? U(t[i++]) : 0; memcpy(&v->base[c], &b, 4); }
    } else if (k == "rand") { v->kind = Var::Rand; v->seed = i < t.size() ? U(t[i++]) : 1; v->lo = i < t.size() ? Fl(t[i++]) : 0; v->hi = i < t.size() ? Fl(t[i++]) : 1; }
    else { *err = "var: unknown kind " + k; return false; }
    return true;
}

static float quant(float x, int bits, bool isHalf) {
    if (isHalf) return halfRound(x);
    if (bits == 8) return roundf(std::min(1.0f, std::max(0.0f, x)) * 255.0f) / 255.0f;
    return x;
}

static void makeTexture(Texture* t, int w, int h, const std::string& fmt, const std::string& pat, uint32_t seed, int levels) {
    int ch = fmt.rfind("rgba", 0) == 0 ? 4 : fmt.rfind("rg", 0) == 0 ? 2 : 1;
    size_t p = fmt.find_first_of("0123456789");
    int bits = atoi(fmt.c_str() + p);
    bool isHalf = fmt.find("16f") != std::string::npos;
    t->w = w; t->h = h; t->levels = levels;
    t->lev.assign(levels, {});
    for (int l = 0; l < levels; l++) {
        int lw = t->width(l), lh = t->height(l);
        auto& d = t->lev[l];
        d.assign(size_t(lw) * lh * 4, 0.0f);
        for (int y = 0; y < lh; y++)
            for (int x = 0; x < lw; x++)
                for (int c = 0; c < 4; c++) {
                    float v;
                    if (c >= ch) v = c == 3 ? 1.0f : 0.0f;
                    else if (pat == "rand") v = unit(hash32(seed, uint32_t(x), uint32_t(y), uint32_t(c * 16 + l)));
                    else if (pat == "ramp") v = (float(x) + 0.5f) / float(lw) * (c == 0) + (float(y) + 0.5f) / float(lh) * (c == 1) + 0.25f * (c >= 2) + 0.1f * float(l);
                    else if (pat == "sdf") {   // glyph-like: signed distance of a disc (negative inside), c0 = d, c1 = -d, c2 = d/2 shifted, c3 = coverage
                        float mn = float(lw < lh ? lw : lh);   // disc of 5 texels at 16 high, centred, in texel units
                        float fx = (float(x) + 0.5f - 0.5f * float(lw)) / mn, fy = (float(y) + 0.5f - 0.5f * float(lh)) / mn;
                        float d = (sqrtf(fx * fx + fy * fy) - 0.3f) * 4.0f;
                        float cov = d < -0.05f ? 1.0f : d > 0.05f ? 0.0f : 0.5f - d * 10.0f;
                        v = c == 0 ? d : c == 1 ? -d : c == 2 ? d * 0.5f + 0.25f : cov;
                    }
                    else if (pat == "signed") v = unit(hash32(seed, uint32_t(x), uint32_t(y), uint32_t(c * 16 + l))) * 2.0f - 1.0f;
                    else if (pat == "checker") v = ((x + y + l) & 1) ? 0.9f : 0.1f + 0.05f * float(c);
                    else v = 0.5f;
                    d[(size_t(y) * lw + x) * 4 + c] = quant(v, bits, isHalf);
                }
    }
}

bool loadCase(const char* path, Case* c, std::string* err) {
    std::ifstream in(path);
    if (!in) { *err = std::string("cannot read case ") + path; return false; }
    std::string line;
    int ln = 0;
    while (std::getline(in, line)) {
        ln++;
        size_t h = line.find('#');
        if (h != std::string::npos) line.resize(h);
        auto t = split(line);
        if (t.empty()) continue;
        const std::string& k = t[0];
        auto need = [&](size_t n) { if (t.size() < n) { *err = "line " + std::to_string(ln) + ": " + k + " wants " + std::to_string(n - 1) + " words"; return false; } return true; };
        if (k == "name") { if (!need(2)) return false; c->name = t[1]; }
        else if (k == "grid") { if (!need(3)) return false; c->W = int(U(t[1])); c->H = int(U(t[2])); if (t.size() > 4) { c->ox = int(U(t[3])); c->oy = int(U(t[4])); } }
        else if (k == "zw") { if (!need(3)) return false; c->z = Fl(t[1]); c->invw = Fl(t[2]); }
        else if (k == "front") { if (!need(2)) return false; c->frontFacing = U(t[1]) != 0; }
        else if (k == "coarse") { if (!need(2)) return false; c->coarse = U(t[1]) != 0; }
        else if (k == "const") {
            if (!need(3)) return false;
            Constant k2{}; k2.index = U(t[1]); k2.nwords = int(std::min<size_t>(4, t.size() - 2));
            for (int i = 0; i < k2.nwords; i++) k2.w[i] = U(t[2 + i]);
            c->consts.push_back(k2);
        }
        else if (k == "var") { if (!need(3)) return false; Var v; if (!parseVar(t, 2, &v, err)) return false; c->vars[t[1]] = v; }
        else if (k == "rt") { if (!need(3)) return false; Var v; if (!parseVar(t, 2, &v, err)) return false; c->rts[int(U(t[1]))] = v; }
        else if (k == "buffer") {
            if (!need(3)) return false;
            Buffer b; const std::string& hx = t[2];
            for (size_t i = 0; i + 1 < hx.size(); i += 2) b.bytes.push_back(uint8_t(strtoul(hx.substr(i, 2).c_str(), nullptr, 16)));
            c->buffers[int(U(t[1]))] = b;
        }
        else if (k == "bufferf") {
            if (!need(6)) return false;
            Buffer b; unsigned n = U(t[2]); uint32_t seed = U(t[3]); float lo = Fl(t[4]), hi = Fl(t[5]);
            b.bytes.resize(size_t(n) * 4);
            for (unsigned i = 0; i < n; i++) { float f = lo + (hi - lo) * unit(hash32(seed, i)); memcpy(&b.bytes[i * 4], &f, 4); }
            c->buffers[int(U(t[1]))] = b;
        }
        else if (k == "bufferfile") {
            if (!need(3)) return false;
            std::ifstream f(t[2], std::ios::binary);
            if (!f) { *err = "cannot read " + t[2]; return false; }
            Buffer b; b.bytes.assign(std::istreambuf_iterator<char>(f), {});
            c->buffers[int(U(t[1]))] = b;
        }
        else if (k == "texture") {
            if (!need(7)) return false;
            Texture tx; makeTexture(&tx, int(U(t[2])), int(U(t[3])), t[4], t[5], U(t[6]), t.size() > 7 ? int(U(t[7])) : 1);
            c->textures[int(U(t[1]))] = tx;
        }
        else if (k == "sampler") {
            if (!need(5)) return false;
            Sampler s; s.addr[0] = s.addr[1] = s.addr[2] = int(U(t[2])); s.mag = int(U(t[3])); s.min = int(U(t[4]));
            if (t.size() > 5) s.mip = int(U(t[5]));
            if (t.size() > 6) s.pixel = U(t[6]) != 0;
            c->samplers[int(U(t[1]))] = s;
        }
        else if (k == "vids") { for (size_t i = 1; i < t.size(); i++) c->vids.push_back(U(t[i])); }
        else if (k == "iid") { if (!need(2)) return false; c->iid = U(t[1]); }
        else { *err = "line " + std::to_string(ln) + ": unknown directive " + k; return false; }
    }
    for (auto& b : c->buffers) { b.second.size = b.second.bytes.size(); b.second.bytes.resize(b.second.size + 65536, 0); }
    makeTexture(&c->nullTex, 1, 1, "rgba8", "const", 0, 1);
    for (auto& v : c->nullTex.lev[0]) v = 0;
    c->nullTexture = &c->nullTex;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------- lanes
namespace {
struct QuadState {
    ucontext_t sched;
    struct L { ucontext_t ctx; char* stack = nullptr; bool done = false, waiting = false; } l[4];
    float slot[4][4] = {}, snap[4][4] = {};
    int cur = 0;
    LaneFn fn = nullptr; void* user = nullptr;
};
thread_local QuadState* Q = nullptr;
const size_t kStack = 1 << 20;

void trampoline() {
    QuadState* q = Q;
    int me = q->cur;
    q->fn(me, q->user);
    q->l[me].done = true;
    swapcontext(&q->l[me].ctx, &q->sched);
}
}  // namespace

void runQuad(LaneFn fn, void* user) {
    QuadState q;
    q.fn = fn; q.user = user;
    Q = &q;
    for (int i = 0; i < 4; i++) {
        q.l[i].stack = static_cast<char*>(malloc(kStack));
        getcontext(&q.l[i].ctx);
        q.l[i].ctx.uc_stack.ss_sp = q.l[i].stack;
        q.l[i].ctx.uc_stack.ss_size = kStack;
        q.l[i].ctx.uc_link = &q.sched;
        makecontext(&q.l[i].ctx, trampoline, 0);
    }
    for (;;) {
        bool alive = false;
        for (int i = 0; i < 4; i++) {
            if (q.l[i].done) continue;
            alive = true;
            if (q.l[i].waiting) continue;
            q.cur = i;
            swapcontext(&q.sched, &q.l[i].ctx);
        }
        if (!alive) break;
        memcpy(q.snap, q.slot, sizeof q.slot);
        for (int i = 0; i < 4; i++) q.l[i].waiting = false;
    }
    for (int i = 0; i < 4; i++) free(q.l[i].stack);
    Q = nullptr;
}

int laneId() { return Q ? Q->cur : 0; }

void quadExchange(const float mine[4], float all[4][4]) {
    QuadState* q = Q;
    int me = q->cur;
    memcpy(q->slot[me], mine, 16);
    q->l[me].waiting = true;
    swapcontext(&q->l[me].ctx, &q->sched);
    memcpy(all, q->snap, sizeof q->snap);
}

float derivative(int axis, bool coarse, float mine) {
    float m[4] = {mine, 0, 0, 0}, all[4][4];
    quadExchange(m, all);
    int me = Q->cur;
    int a, b;   // lane b - lane a
    if (axis == 0) { int row = coarse ? 0 : (me >> 1); a = row * 2; b = a + 1; }
    else { int col = coarse ? 0 : (me & 1); a = col; b = col + 2; }
    return all[b][0] - all[a][0];
}

// ---------------------------------------------------------------------------------------------------------------- textures
static int wrapIndex(int i, int n, int mode, bool* outside) {
    *outside = false;
    switch (mode) {
    case 1: return std::min(std::max(i, 0), n - 1);
    case 2: return ((i % n) + n) % n;
    case 3: { int p = 2 * n; int m = ((i % p) + p) % p; return m < n ? m : p - 1 - m; }
    default: if (i < 0 || i >= n) *outside = true; return std::min(std::max(i, 0), n - 1);
    }
}

static void fetchTexel(const Texture* t, const Sampler* s, int x, int y, int l, float out[4]) {
    bool o1, o2;
    int xi = wrapIndex(x, t->width(l), s->addr[0], &o1), yi = wrapIndex(y, t->height(l), s->addr[1], &o2);
    if (o1 || o2) {
        float a = s->addr[0] == 4 || s->addr[1] == 4 ? 1.0f : 0.0f;   // clamp_to_zero is transparent black
        float v = (a == 1.0f && s->border == 2) ? 1.0f : 0.0f;
        float al = (a == 1.0f) ? (s->border == 0 ? 0.0f : 1.0f) : 0.0f;
        out[0] = out[1] = out[2] = v; out[3] = al;
        return;
    }
    memcpy(out, &t->lev[l][(size_t(yi) * t->width(l) + xi) * 4], 16);
}

void texel(const Texture* t, int x, int y, int level, float out[4]) {
    level = std::min(std::max(level, 0), t->levels - 1);
    if (x < 0 || y < 0 || x >= t->width(level) || y >= t->height(level)) { out[0] = out[1] = out[2] = out[3] = 0; return; }
    memcpy(out, &t->lev[level][(size_t(y) * t->width(level) + x) * 4], 16);
}

static void sampleLevel(const Texture* t, const Sampler* s, const float coord[2], const int off[2], int l, bool linear, float out[4]) {
    float tx = s->pixel ? coord[0] : coord[0] * float(t->width(l)), ty = s->pixel ? coord[1] : coord[1] * float(t->height(l));
    if (!linear) {
        fetchTexel(t, s, int(floorf(tx)) + off[0], int(floorf(ty)) + off[1], l, out);
        return;
    }
    tx -= 0.5f; ty -= 0.5f;
    float fx = floorf(tx), fy = floorf(ty), ax = tx - fx, ay = ty - fy;
    int x0 = int(fx) + off[0], y0 = int(fy) + off[1];
    float a[4], b[4], c[4], d[4];
    fetchTexel(t, s, x0, y0, l, a); fetchTexel(t, s, x0 + 1, y0, l, b);
    fetchTexel(t, s, x0, y0 + 1, l, c); fetchTexel(t, s, x0 + 1, y0 + 1, l, d);
    for (int i = 0; i < 4; i++) out[i] = (a[i] * (1 - ax) + b[i] * ax) * (1 - ay) + (c[i] * (1 - ax) + d[i] * ax) * ay;
}

void sample(const Texture* t, const void* smp, const float coord[2], const int off[2], int mode, float lodArg, float minLod,
            const float gradX[2], const float gradY[2], float out[4]) {
    Sampler word;
    const Sampler* s = static_cast<const Sampler*>(smp);
    if (s->magic != 0x534d504c) { word = decodeSamplerWord(*static_cast<const uint64_t*>(smp)); s = &word; }
    float lod = 0;
    float dxy[2][2] = {{0, 0}, {0, 0}};
    if (mode == 0) {
        for (int c = 0; c < 2; c++) {
            dxy[0][c] = derivative(0, false, coord[c]);
            dxy[1][c] = derivative(1, false, coord[c]);
        }
    } else if (mode == 2) {
        dxy[0][0] = gradX[0]; dxy[0][1] = gradX[1]; dxy[1][0] = gradY[0]; dxy[1][1] = gradY[1];
    }
    if (mode == 1) lod = lodArg;
    else {
        float sx = s->pixel ? 1.0f : float(t->w), sy = s->pixel ? 1.0f : float(t->h);
        float rx = hypotf(dxy[0][0] * sx, dxy[0][1] * sy), ry = hypotf(dxy[1][0] * sx, dxy[1][1] * sy);
        float rho = std::max(rx, ry);
        lod = rho > 0 ? log2f(rho) : -126.0f;
        if (mode == 0) lod += lodArg;   // the bias
    }
    float lo = std::max(s->lodMin, minLod), hi = std::min(s->lodMax, float(t->levels - 1));
    lod = std::min(std::max(lod, lo), std::max(lo, hi));
    bool mag = lod <= 0;
    bool linear = (mag ? s->mag : s->min) != 0;
    if (s->mip == 0) { sampleLevel(t, s, coord, off, 0, linear, out); return; }
    if (s->mip == 1) { int l = std::min(std::max(int(floorf(lod + 0.5f)), 0), t->levels - 1); sampleLevel(t, s, coord, off, l, linear, out); return; }
    int l0 = std::min(std::max(int(floorf(lod)), 0), t->levels - 1), l1 = std::min(l0 + 1, t->levels - 1);
    float f = lod - float(l0);
    if (f < 0) f = 0;
    float a[4], b[4];
    sampleLevel(t, s, coord, off, l0, linear, a); sampleLevel(t, s, coord, off, l1, linear, b);
    for (int i = 0; i < 4; i++) out[i] = a[i] * (1 - f) + b[i] * f;
}

// ---------------------------------------------------------------------------------------------------------------- output
void emit(int x, int y, const char* name, int n, bool half, const float* v) {
    char buf[512];
    int p = snprintf(buf, sizeof buf, "OUT %d %d %s %d %c", x, y, name, n, half ? 'h' : 'f');
    for (int i = 0; i < n && i < 4; i++) {
        uint32_t b; memcpy(&b, &v[i], 4);
        p += snprintf(buf + p, sizeof buf - size_t(p), " %08x", b);
    }
    puts(buf);
}
void emitDiscard(int x, int y) { printf("DISCARD %d %d\n", x, y); }
void flushEmit() { fflush(stdout); }

}  // namespace rt

// ---------------------------------------------------------------------------------------------------------------- C ABI for the generated reference programs
using namespace rt;
extern "C" {
void* rt_case_load(const char* path) {
    Case* c = new Case;
    std::string err;
    if (!loadCase(path, c, &err)) { fprintf(stderr, "rt: %s\n", err.c_str()); exit(2); }
    return c;
}
struct GridJob { Case* c; void (*fn)(void*, int, int, int, void*); void* user; int qx, qy; };
static void gridLane(int lane, void* u) {
    GridJob* j = static_cast<GridJob*>(u);
    int x = j->c->ox + j->qx * 2 + (lane & 1), y = j->c->oy + j->qy * 2 + (lane >> 1);
    j->fn(j->c, x, y, lane, j->user);
}
void rt_run_grid(void* cv, void (*fn)(void*, int, int, int, void*), void* user) {
    Case* c = static_cast<Case*>(cv);
    if (!c->vids.empty()) {   // a vertex stage: one invocation per vertex id, x is its index
        for (size_t i = 0; i < c->vids.size(); i++) fn(c, int(i), 0, int(i), user);
        flushEmit();
        return;
    }
    for (int qy = 0; qy < c->H / 2; qy++)
        for (int qx = 0; qx < c->W / 2; qx++) {
            GridJob j{c, fn, user, qx, qy};
            runQuad(gridLane, &j);
        }
    flushEmit();
}
// accessors for the generated wrapper (plain scalars and pointers, so the IR needs no C++ ABI)
float rt_pos(void* cv, int x, int y, int comp) {
    Case* c = static_cast<Case*>(cv);
    float v[4] = {float(x) + 0.5f, float(y) + 0.5f, c->z, c->invw};
    return v[comp];
}
float rt_var(void* cv, const char* name, int x, int y, int comp) {
    Case* c = static_cast<Case*>(cv);
    auto it = c->vars.find(name);
    if (it == c->vars.end()) { fprintf(stderr, "rt: the case has no var %s\n", name); exit(2); }
    float v[4]; it->second.at(x, y, v);
    return v[comp];
}
float rt_rtin(void* cv, int idx, int x, int y, int comp) {
    Case* c = static_cast<Case*>(cv);
    auto it = c->rts.find(idx);
    if (it == c->rts.end()) { fprintf(stderr, "rt: the case has no rt %d\n", idx); exit(2); }
    float v[4]; it->second.at(x, y, v);
    return v[comp];
}
int rt_front(void* cv) { return static_cast<Case*>(cv)->frontFacing; }
void* rt_buf(void* cv, int idx) {
    Case* c = static_cast<Case*>(cv);
    auto it = c->buffers.find(idx);
    if (it == c->buffers.end()) { fprintf(stderr, "rt: the case has no buffer %d\n", idx); exit(2); }
    return it->second.bytes.data();
}
void* rt_tex(void* cv, int idx) {
    Case* c = static_cast<Case*>(cv);
    auto it = c->textures.find(idx);
    return it == c->textures.end() ? const_cast<Texture*>(c->nullTexture) : &it->second;
}
void* rt_smp(void* cv, int idx) {
    Case* c = static_cast<Case*>(cv);
    static Sampler dflt;
    auto it = c->samplers.find(idx);
    return it == c->samplers.end() ? &dflt : &it->second;
}
unsigned rt_vid(void* cv, int i) { return static_cast<Case*>(cv)->vids[size_t(i)]; }
unsigned rt_iid(void* cv) { return static_cast<Case*>(cv)->iid; }
void* rt_null_tex(void* cv) { return const_cast<Texture*>(static_cast<Case*>(cv)->nullTexture); }
int rt_is_null_tex(void* cv, const void* t) { return t == static_cast<Case*>(cv)->nullTexture; }
static int discardFlag = 0;
void rt_set_discard() { discardFlag = 1; }
int rt_take_discard() { int d = discardFlag; discardFlag = 0; return d; }
int rt_coarse(void* cv) { return static_cast<Case*>(cv)->coarse; }
void rt_out(int x, int y, const char* name, int n, int half, float* v) { emit(x, y, name, n, half != 0, v); }
void rt_out_rt(int x, int y, int idx, int n, int half, float* v) { char nm[16]; snprintf(nm, sizeof nm, "rt%d", idx); emit(x, y, nm, n, half != 0, v); }
void rt_discard(int x, int y) { emitDiscard(x, y); }
// intrinsics (called from the stub bodies the wrapper generator writes)
float rt_ddx(void* cv, float v) { return derivative(0, static_cast<Case*>(cv)->coarse, v); }
float rt_ddy(void* cv, float v) { return derivative(1, static_cast<Case*>(cv)->coarse, v); }
// mode 0 implicit (lodArg = bias), 1 level, 2 gradient
void rt_sample(const void* tex, const void* smp, float u, float v, int ox, int oy, int mode, float lodArg, float minLod,
               float gx0, float gx1, float gy0, float gy1, float* out) {
    float c[2] = {u, v}, gx[2] = {gx0, gx1}, gy[2] = {gy0, gy1};
    int off[2] = {ox, oy};
    sample(static_cast<const Texture*>(tex), smp, c, off, mode, lodArg, minLod, gx, gy, out);
}
void rt_read(const void* tex, int x, int y, int level, float* out) { texel(static_cast<const Texture*>(tex), x, y, level, out); }
int rt_tex_w(const void* tex, int l) { return static_cast<const Texture*>(tex)->width(l); }
int rt_tex_h(const void* tex, int l) { return static_cast<const Texture*>(tex)->height(l); }
int rt_tex_levels(const void* tex) { return static_cast<const Texture*>(tex)->levels; }
}
