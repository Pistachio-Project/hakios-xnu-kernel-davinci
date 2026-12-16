// diffnir: run our front end's NIR on the host (an interpreter), over the case file's pixel grid. See README.md.
// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include <map>
#include <string>
#include <vector>

#include "nir.h"
#include "nir_builder.h"

#include "nir_air.h"
#include "util/ralloc.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_nir.h"
#include "ir3/ir3_shader.h"
#include "common/freedreno_dev_info.h"
#include "rt.hpp"
extern "C++" {}



extern "C" {
#include "nir_constant_expressions.h"
}
#include <math.h>

namespace {

struct Val { nir_const_value c[NIR_MAX_VEC_COMPONENTS]; };

struct Shader {
    nir_shader* nir = nullptr;
    air_shader_info info{};
    rt::Case* cs = nullptr;
    bool trace = false;
};
Shader* G = nullptr;

[[noreturn]] void die(const char* fmt, const char* what) {
    fprintf(stderr, "diffnir: ");
    fprintf(stderr, fmt, what);
    fprintf(stderr, "\n");
    exit(1);
}

struct State {
    std::vector<Val> ssa;
    std::map<const nir_variable*, Val> vars;
    std::vector<uint8_t> scratch;
    std::map<std::string, std::pair<int, Val>> outs;   // name -> (bit size, value), kept in order of first write below
    std::vector<std::string> outOrder;
    bool discarded = false;
    const nir_block* prev = nullptr;
    int x = 0, y = 0, lane = 0;
    unsigned steps = 0;
};

enum Flow { NORMAL, BREAK, CONTINUE, RETURN };

float asF(const nir_const_value& v, unsigned bits) {
    if (bits == 16) { _Float16 h; uint16_t u = v.u16; memcpy(&h, &u, 2); return float(h); }
    return v.f32;
}

const air_resource* findResource(air_resource_kind k, unsigned index) {
    for (unsigned i = 0; i < G->info.num_resources; i++)
        if (G->info.resources[i].kind == k && G->info.resources[i].index == index) return &G->info.resources[i];
    return nullptr;
}

std::string outName(const nir_variable* v) {
    int loc = v->data.location;
    if (G->nir->info.stage == MESA_SHADER_FRAGMENT) {
        if (loc >= FRAG_RESULT_DATA0) return "rt" + std::to_string(loc - FRAG_RESULT_DATA0);
        if (loc == FRAG_RESULT_DEPTH) return "depth";
        return std::string("out") + v->name;
    }
    if (loc == VARYING_SLOT_POS) return "pos";
    return std::string("v:") + v->name;
}

nir_const_value* srcv(State& s, const nir_src& src) { return s.ssa[src.ssa->index].c; }

void storeDef(State& s, const nir_def& d, const nir_const_value* v) {
    memcpy(s.ssa[d.index].c, v, sizeof(nir_const_value) * d.num_components);
}

nir_const_value fbits(float f, unsigned bits) {
    nir_const_value v{};
    if (bits == 16) { _Float16 h = _Float16(f); uint16_t u; memcpy(&u, &h, 2); v.u16 = u; }
    else v.f32 = f;
    return v;
}

void readBuf(const uint8_t* base, size_t size, unsigned byteOff, unsigned n, unsigned bits, nir_const_value* out) {
    unsigned eb = bits / 8;
    for (unsigned i = 0; i < n; i++) {
        uint64_t u = 0;
        size_t o = size_t(byteOff) + size_t(i) * eb;
        if (o + eb <= size) memcpy(&u, base + o, eb);
        switch (bits) { case 8: out[i].u8 = uint8_t(u); break; case 16: out[i].u16 = uint16_t(u); break; case 32: out[i].u32 = uint32_t(u); break; default: out[i].u64 = u; }
    }
}

nir_const_value vectorComp(const float f, const nir_variable* v, unsigned bits) {
    nir_const_value c{};
    glsl_base_type bt = glsl_get_base_type(glsl_without_array_or_matrix(v->type));
    if (bt == GLSL_TYPE_FLOAT || bt == GLSL_TYPE_FLOAT16) return fbits(f, bits);
    uint32_t u; memcpy(&u, &f, 4);
    if (bits == 8) c.u8 = uint8_t(u); else if (bits == 16) c.u16 = uint16_t(u); else if (bits == 1) c.b = u != 0; else c.u32 = u;
    return c;
}

void doTex(State& s, nir_tex_instr* t) {
    const rt::Texture* tex = nullptr;
    auto it = G->cs->textures.find(int(t->texture_index));
    tex = it != G->cs->textures.end() ? &it->second : G->cs->nullTexture;
    rt::Sampler smp;
    bool haveSmp = false;
    const air_resource* sr = nir_tex_instr_need_sampler(t) ? findResource(AIR_RESOURCE_SAMPLER, t->sampler_index) : nullptr;
    if (nir_tex_instr_need_sampler(t)) {
        if (sr && sr->inline_sampler) {
            const air_sampler_state& a = sr->sampler;
            for (int i = 0; i < 3; i++) smp.addr[i] = int(a.address[i]);
            smp.mag = int(a.mag_filter); smp.min = int(a.min_filter); smp.mip = int(a.mip_filter); smp.pixel = a.pixel_coord;
            smp.compare = a.compare_func;
            auto h = [](uint16_t b) { _Float16 x; memcpy(&x, &b, 2); return float(x); };
            smp.lodMin = h(a.lod_min); smp.lodMax = h(a.lod_max); smp.border = int(a.border_color);
            haveSmp = true;
        } else {
            auto si = G->cs->samplers.find(int(t->sampler_index));
            if (si != G->cs->samplers.end()) smp = si->second;
            haveSmp = true;
        }
    }
    (void)haveSmp;
    nir_const_value* coord = nullptr; unsigned ccomp = 0;
    nir_const_value* lod = nullptr; nir_const_value* bias = nullptr; nir_const_value *ddx = nullptr, *ddy = nullptr, *off = nullptr, *minl = nullptr;
    unsigned lodBits = 32, ddxBits = 32;
    for (unsigned i = 0; i < t->num_srcs; i++) {
        nir_const_value* v = srcv(s, t->src[i].src);
        unsigned nc = nir_src_num_components(t->src[i].src), bs = nir_src_bit_size(t->src[i].src);
        switch (t->src[i].src_type) {
        case nir_tex_src_coord: coord = v; ccomp = nc; break;
        case nir_tex_src_lod: lod = v; lodBits = bs; break;
        case nir_tex_src_bias: bias = v; lodBits = bs; break;
        case nir_tex_src_ddx: ddx = v; ddxBits = bs; break;
        case nir_tex_src_ddy: ddy = v; break;
        case nir_tex_src_offset: off = v; break;
        case nir_tex_src_min_lod: minl = v; break;
        default: die("tex source %s not served", std::to_string(int(t->src[i].src_type)).c_str()); break;
        }
    }
    unsigned bits = t->def.bit_size;
    float res[4] = {0, 0, 0, 0};
    int o[2] = {0, 0};
    if (off) { o[0] = off[0].i32; o[1] = off[1].i32; }
    if (t->op == nir_texop_txs) {
        int l = lod ? int(lod[0].i32) : 0;
        nir_const_value r[4] = {};
        r[0].u32 = unsigned(tex->width(l)); r[1].u32 = unsigned(tex->height(l));
        storeDef(s, t->def, r);
        return;
    }
    if (t->op == nir_texop_query_levels) { nir_const_value r[1] = {}; r[0].u32 = unsigned(tex->levels); storeDef(s, t->def, r); return; }
    if (t->op == nir_texop_txf) {
        nir_const_value r[4] = {};
        float tv[4];
        rt::texel(tex, int(coord[0].i32), int(coord[1].i32), lod ? int(lod[0].i32) : 0, tv);
        for (int c = 0; c < 4; c++) r[c] = fbits(tv[c], bits);
        storeDef(s, t->def, r);
        return;
    }
    float cf[2] = {asF(coord[0], nir_src_bit_size(t->src[0].src)), asF(coord[1], nir_src_bit_size(t->src[0].src))};
    (void)ccomp;
    (void)ddxBits;
    int mode; float arg = 0; float gx[2] = {0, 0}, gy[2] = {0, 0};
    if (t->op == nir_texop_tex) mode = 0;
    else if (t->op == nir_texop_txb) { mode = 0; arg = asF(bias[0], lodBits); }
    else if (t->op == nir_texop_txl) { mode = 1; arg = asF(lod[0], lodBits); }
    else if (t->op == nir_texop_txd) { mode = 2; gx[0] = asF(ddx[0], ddxBits); gx[1] = asF(ddx[1], ddxBits); gy[0] = asF(ddy[0], ddxBits); gy[1] = asF(ddy[1], ddxBits); }
    else die("tex op %s not served", std::to_string(int(t->op)).c_str());
    rt::sample(tex, &smp, cf, o, mode, arg, minl ? asF(minl[0], 32) : 0.0f, gx, gy, res);
    nir_const_value r[4] = {};
    for (int c = 0; c < 4; c++) r[c] = fbits(res[c], bits);
    storeDef(s, t->def, r);
}

void doIntrinsic(State& s, nir_intrinsic_instr* in) {
    nir_const_value r[NIR_MAX_VEC_COMPONENTS] = {};
    unsigned n = in->def.num_components, bits = in->def.bit_size;
    switch (in->intrinsic) {
    case nir_intrinsic_nop: return;
    case nir_intrinsic_load_ubo:
    case nir_intrinsic_load_ssbo: {
        unsigned idx = srcv(s, in->src[0])[0].u32, off = unsigned(srcv(s, in->src[1])[0].u32);
        auto b = G->cs->buffers.find(int(idx));
        if (b == G->cs->buffers.end()) { fprintf(stderr, "diffnir: the case has no buffer %u (a %s)\n", idx, nir_intrinsic_infos[in->intrinsic].name); exit(2); }
        readBuf(b->second.bytes.data(), b->second.size, off, n, bits, r);
        break;
    }
    case nir_intrinsic_load_scratch: {
        unsigned off = srcv(s, in->src[0])[0].u32;
        readBuf(s.scratch.data(), s.scratch.size(), off, n, bits, r);
        break;
    }
    case nir_intrinsic_store_scratch: {
        nir_const_value* v = srcv(s, in->src[0]);
        unsigned off = srcv(s, in->src[1])[0].u32, wm = nir_intrinsic_write_mask(in), eb = nir_src_bit_size(in->src[0]) / 8;
        for (unsigned i = 0; i < nir_src_num_components(in->src[0]); i++) {
            if (!(wm & (1u << i))) continue;
            size_t o = size_t(off) + size_t(i) * eb;
            if (o + eb > s.scratch.size()) s.scratch.resize(o + eb);
            memcpy(&s.scratch[o], &v[i], eb);
        }
        return;
    }
    case nir_intrinsic_load_deref: {
        nir_deref_instr* d = nir_src_as_deref(in->src[0]);
        if (d->deref_type != nir_deref_type_var) die("a %s deref is not served", "non-variable");
        const nir_variable* v = d->var;
        if (v->data.mode == nir_var_shader_in) {
            std::string name = v->name;
            auto it = G->cs->vars.find(name);
            if (it == G->cs->vars.end()) die("the case has no var %s (a fragment input)", name.c_str());
            float f[4]; it->second.at(s.x, s.y, f);
            for (unsigned i = 0; i < n; i++) r[i] = vectorComp(f[i], v, bits);
        } else if (v->data.mode == nir_var_system_value) {
            if (v->data.location != SYSTEM_VALUE_FRAG_COORD) die("system value %s not served", gl_system_value_name(gl_system_value(v->data.location)));
            float f[4] = {float(s.x) + 0.5f, float(s.y) + 0.5f, G->cs->z, G->cs->invw};
            for (unsigned i = 0; i < n; i++) r[i].f32 = f[i];
        } else {
            auto it = s.vars.find(v);
            if (it != s.vars.end()) {
                // (a variable's value is kept per component, as written)
                for (unsigned i = 0; i < n; i++) r[i] = it->second.c[nir_intrinsic_has_component(in) ? i : i];
            }
        }
        break;
    }
    case nir_intrinsic_store_deref: {
        nir_deref_instr* d = nir_src_as_deref(in->src[0]);
        if (d->deref_type != nir_deref_type_var) die("a %s deref is not served", "non-variable");
        const nir_variable* v = d->var;
        nir_const_value* val = srcv(s, in->src[1]);
        unsigned wm = nir_intrinsic_write_mask(in);
        Val& dst = s.vars[v];
        for (unsigned i = 0; i < nir_src_num_components(in->src[1]); i++) if (wm & (1u << i)) dst.c[i] = val[i];
        if (v->data.mode == nir_var_shader_out) {
            std::string nm = outName(v);
            if (!s.outs.count(nm)) s.outOrder.push_back(nm);
            s.outs[nm] = {int(glsl_get_bit_size(glsl_without_array_or_matrix(v->type))), dst};
            if (G->nir->info.stage == MESA_SHADER_FRAGMENT) { /* components count */ }
        }
        return;
    }
    case nir_intrinsic_load_output: {
        unsigned loc = nir_intrinsic_io_semantics(in).location;
        if (loc < FRAG_RESULT_DATA0) die("load_output of location %s", gl_frag_result_name(gl_frag_result(loc)));
        auto it = G->cs->rts.find(int(loc - FRAG_RESULT_DATA0));
        if (it == G->cs->rts.end()) { fprintf(stderr, "diffnir: the case has no rt %d (a framebuffer fetch)\n", int(loc - FRAG_RESULT_DATA0)); exit(2); }
        float f[4]; it->second.at(s.x, s.y, f);
        for (unsigned i = 0; i < n; i++) r[i] = fbits(f[i], bits);
        break;
    }
    case nir_intrinsic_load_front_face: r[0].b = G->cs->frontFacing; break;
    case nir_intrinsic_load_vertex_id: r[0].u32 = s.lane < int(G->cs->vids.size()) ? G->cs->vids[size_t(s.lane)] : 0; break;
    case nir_intrinsic_load_instance_id: r[0].u32 = G->cs->iid; break;
    case nir_intrinsic_load_base_instance:
    case nir_intrinsic_load_base_vertex: r[0].u32 = 0; break;
    case nir_intrinsic_ddx: case nir_intrinsic_ddy:
    case nir_intrinsic_ddx_fine: case nir_intrinsic_ddy_fine:
    case nir_intrinsic_ddx_coarse: case nir_intrinsic_ddy_coarse: {
        bool y = in->intrinsic == nir_intrinsic_ddy || in->intrinsic == nir_intrinsic_ddy_fine || in->intrinsic == nir_intrinsic_ddy_coarse;
        // plain ddx/ddy is what ir3 emits as dsx/dsy, the COARSE form (ir3_compiler_nir.c: ddx and ddx_coarse share a case); only
        // ddx_fine is the per-row one. Metal's derivative is the per-row one, so a front end that emits plain ddx must show as a DIFF.
        bool coarse = in->intrinsic == nir_intrinsic_ddx_coarse || in->intrinsic == nir_intrinsic_ddy_coarse ||
                      in->intrinsic == nir_intrinsic_ddx || in->intrinsic == nir_intrinsic_ddy || G->cs->coarse;
        nir_const_value* v = srcv(s, in->src[0]);
        for (unsigned i = 0; i < n; i++) {
            // one exchange per component keeps every lane's sequence of exchanges equal whatever its control flow
            float d = rt::derivative(y ? 1 : 0, coarse, asF(v[i], bits));
            r[i] = fbits(d, bits);
        }
        break;
    }
    case nir_intrinsic_demote: s.discarded = true; return;
    case nir_intrinsic_terminate: s.discarded = true; return;
    case nir_intrinsic_demote_if:
    case nir_intrinsic_terminate_if: if (srcv(s, in->src[0])[0].b) s.discarded = true; return;
    default:
        die("intrinsic %s not served", nir_intrinsic_infos[in->intrinsic].name);
    }
    storeDef(s, in->def, r);
}

void doAlu(State& s, nir_alu_instr* alu) {
    nir_const_value src[NIR_ALU_MAX_INPUTS][NIR_MAX_VEC_COMPONENTS];
    unsigned bit_size = 0;
    if (!nir_alu_type_get_type_size(nir_op_infos[alu->op].output_type)) bit_size = alu->def.bit_size;
    for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++) {
        if (bit_size == 0 && !nir_alu_type_get_type_size(nir_op_infos[alu->op].input_types[i])) bit_size = alu->src[i].src.ssa->bit_size;
        nir_const_value* sv = s.ssa[alu->src[i].src.ssa->index].c;
        for (unsigned j = 0; j < nir_ssa_alu_instr_src_components(alu, i); j++) src[i][j] = sv[alu->src[i].swizzle[j]];
    }
    if (bit_size == 0) bit_size = 32;
    nir_const_value dest[NIR_MAX_VEC_COMPONENTS];
    nir_const_value* srcs[NIR_ALU_MAX_INPUTS];
    memset(dest, 0, sizeof dest);
    for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++) srcs[i] = src[i];
    nir_eval_const_opcode(alu->op, dest, alu->def.num_components, bit_size, srcs, G->nir->info.float_controls_execution_mode);
    storeDef(s, alu->def, dest);
}

Flow execList(State& s, exec_list* l);

Flow execBlock(State& s, nir_block* b) {
    // phis first, all read before any is written (they are parallel)
    std::vector<std::pair<const nir_def*, Val>> pend;
    nir_foreach_phi(phi, b) {
        const nir_phi_src* take = nullptr;
        nir_foreach_phi_src(ps, phi) if (ps->pred == s.prev) take = ps;
        if (!take) die("a phi with no source for the block before it (%s)", "block order");
        Val v; memcpy(v.c, s.ssa[take->src.ssa->index].c, sizeof v.c);
        pend.push_back({&phi->def, v});
    }
    for (auto& p : pend) memcpy(s.ssa[p.first->index].c, p.second.c, sizeof(nir_const_value) * p.first->num_components);
    Flow f = NORMAL;
    nir_foreach_instr(instr, b) {
        if (++s.steps > 50000000u) die("%s", "more than 5e7 instructions in one lane (a loop that does not end?)");
        switch (instr->type) {
        case nir_instr_type_phi: break;
        case nir_instr_type_load_const: {
            nir_load_const_instr* lc = nir_instr_as_load_const(instr);
            memcpy(s.ssa[lc->def.index].c, lc->value, sizeof(nir_const_value) * lc->def.num_components);
            break;
        }
        case nir_instr_type_undef: memset(s.ssa[nir_instr_as_undef(instr)->def.index].c, 0, sizeof(Val)); break;
        case nir_instr_type_alu: doAlu(s, nir_instr_as_alu(instr)); break;
        case nir_instr_type_intrinsic: doIntrinsic(s, nir_instr_as_intrinsic(instr)); break;
        case nir_instr_type_tex: doTex(s, nir_instr_as_tex(instr)); break;
        case nir_instr_type_deref: break;   // (resolved at its use: variables only)
        case nir_instr_type_jump:
            switch (nir_instr_as_jump(instr)->type) {
            case nir_jump_break: f = BREAK; break;
            case nir_jump_continue: f = CONTINUE; break;
            case nir_jump_return: f = RETURN; break;
            default: die("jump %s not served", "halt/goto");
            }
            break;
        default: die("instruction type %d not served", std::to_string(int(instr->type)).c_str());
        }
        if (f != NORMAL) break;
    }
    s.prev = b;
    return f;
}

Flow execList(State& s, exec_list* l) {
    foreach_list_typed(nir_cf_node, node, node, l) {
        Flow f = NORMAL;
        switch (node->type) {
        case nir_cf_node_block: f = execBlock(s, nir_cf_node_as_block(node)); break;
        case nir_cf_node_if: {
            nir_if* i = nir_cf_node_as_if(node);
            bool c = s.ssa[i->condition.ssa->index].c[0].b;
            f = execList(s, c ? &i->then_list : &i->else_list);
            break;
        }
        case nir_cf_node_loop: {
            nir_loop* lp = nir_cf_node_as_loop(node);
            for (;;) {
                Flow b = execList(s, &lp->body);
                if (b == BREAK) break;
                if (b == RETURN) { f = RETURN; break; }
            }
            break;
        }
        default: die("%s", "cf node not served");
        }
        if (f != NORMAL) return f;
    }
    return NORMAL;
}

void laneMain(int lane, void* user) {
    int qx = *static_cast<int*>(user), qy = static_cast<int*>(user)[1];
    bool vertex = static_cast<int*>(user)[2] == 1;
    State s;
    s.lane = lane;
    s.x = vertex ? qx : G->cs->ox + qx * 2 + (lane & 1);
    s.y = vertex ? 0 : G->cs->oy + qy * 2 + (lane >> 1);
    nir_function_impl* impl = nir_shader_get_entrypoint(G->nir);
    s.ssa.resize(impl->ssa_alloc);
    s.scratch.assign(size_t(G->nir->scratch_size) + 64, 0);
    execList(s, &impl->body);
    if (s.discarded) { rt::emitDiscard(s.x, s.y); return; }
    for (const std::string& nm : s.outOrder) {
        auto& o = s.outs[nm];
        float f[4];
        unsigned nc = 4;
        for (unsigned i = 0; i < 4; i++) f[i] = asF(o.second.c[i], unsigned(o.first));
        // components the variable has
        nir_foreach_variable_with_modes(v, G->nir, nir_var_shader_out) if (outName(v) == nm) nc = glsl_get_vector_elements(v->type);
        rt::emit(s.x, s.y, nm.c_str(), int(nc), o.first == 16, f);
    }
}

}  // namespace

static std::vector<uint8_t> slurp(const char* p) {
    std::vector<uint8_t> v;
    FILE* f = fopen(p, "rb");
    if (!f) return v;
    fseek(f, 0, SEEK_END); v.resize(size_t(ftell(f))); fseek(f, 0, SEEK_SET);
    if (fread(v.data(), 1, v.size(), f) != v.size()) v.clear();
    fclose(f);
    return v;
}

int main(int argc, char** argv) {
    const char* module = nullptr; const char* casePath = nullptr; const char* fn = nullptr; bool printNir = false, optimise = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--nir")) printNir = true;
        else if (!strcmp(argv[i], "--opt")) optimise = true;
        else if (!strcmp(argv[i], "-f") && i + 1 < argc) fn = argv[++i];
        else if (!module) module = argv[i];
        else casePath = argv[i];
    }
    if (!module) { fprintf(stderr, "usage: diffnir [--nir] [-f FUNCTION] MODULE.air.bc|LIB.metallib CASE\n"); return 2; }
    rt::Case cs;
    std::string err;
    if (casePath && !rt::loadCase(casePath, &cs, &err)) { fprintf(stderr, "diffnir: %s\n", err.c_str()); return 2; }
    std::vector<uint8_t> bc = slurp(module);
    void* mem = ralloc_context(nullptr);
    const void* bits = bc.data(); size_t size = bc.size();
    if (fn) {
        air_metallib lib{}; const char* e = nullptr;
        if (!air_metallib_parse(mem, bc.data(), bc.size(), &lib, &e)) { fprintf(stderr, "diffnir: %s\n", e); return 2; }
        bits = nullptr;
        for (unsigned i = 0; i < lib.num_functions; i++) if (!strcmp(lib.functions[i].name, fn)) { bits = lib.functions[i].bitcode; size = lib.functions[i].bitcode_size; }
        if (!bits) { fprintf(stderr, "diffnir: no function %s\n", fn); return 2; }
    }
    fd_dev_id id{}; id.gpu_id = 0; id.chip_id = 0x06010800;
    glsl_type_singleton_init_or_ref();
    ir3_compiler_options o{}; o.bindless_fb_read_descriptor = -1;
    ir3_compiler* comp = ir3_compiler_create(nullptr, &id, fd_dev_info_raw(&id), &o);
    air_constant_value* consts = nullptr;
    unsigned n = air_module_function_constants(mem, bits, size, &consts);
    for (auto& c : cs.consts) for (unsigned i = 0; i < n; i++) if (consts[i].index == c.index) {
        consts[i].bits = c.w[0] | (c.nwords > 1 ? uint64_t(c.w[1]) << 32 : 0);
        consts[i].bits_hi = c.nwords > 2 ? (c.w[2] | (c.nwords > 3 ? uint64_t(c.w[3]) << 32 : 0)) : 0;
        consts[i].supplied = true;
    }
    air_to_nir_options opt{}; opt.constants = consts; opt.num_constants = n; opt.unlinked_calls_undef = true;
    air_shader_info info{}; const char* e = nullptr;
    nir_shader* nir = air_to_nir(mem, bits, size, nullptr, &opt, ir3_get_compiler_options(comp), &info, &e);
    if (!nir) { fprintf(stderr, "diffnir: front end: %s\n", e ? e : "?"); return 1; }
    if (optimise) {
        // the generic optimisation loop of ir3_finalize_nir (what the driver does to this NIR before it lowers it for the Adreno), so a
        // Mesa optimisation that is wrong for the front end's idioms (f16, undef, nsz) shows up here; the ir3-specific lowering is not run
        nir_lower_global_vars_to_local(nir);
        nir_lower_vars_to_ssa(nir);
        for (int i = 0; i < 16; i++) {
            bool p = false;
            p |= nir_copy_prop(nir); p |= nir_opt_dce(nir); p |= nir_opt_constant_folding(nir); p |= nir_opt_algebraic(nir);
            p |= nir_opt_cse(nir); p |= nir_opt_dead_cf(nir); p |= nir_opt_peephole_select(nir, 8, true, true);
            p |= nir_opt_remove_phis(nir); p |= nir_opt_if(nir, nir_opt_if_optimize_phi_true_false); p |= nir_opt_undef(nir);
            p |= nir_opt_algebraic_late(nir); p |= nir_opt_dce(nir);
            if (!p) break;
        }
        nir_lower_alu_to_scalar(nir, nullptr, nullptr);
        nir_lower_phis_to_scalar(nir, true);
        nir_opt_copy_prop_vars(nir); nir_opt_dce(nir); nir_copy_prop(nir);
    }
    if (printNir) { nir_print_shader(nir, stdout); return 0; }
    Shader sh; sh.nir = nir; sh.info = info; sh.cs = &cs;
    G = &sh;
    if (casePath == nullptr) return 0;
    if (!cs.vids.empty()) {   // a vertex stage: one invocation per vertex id (x is its index), no quads
        for (size_t i = 0; i < cs.vids.size(); i++) {
            int q[3] = {int(i), 0, 1};
            laneMain(int(i), q);
        }
        rt::flushEmit();
        return 0;
    }
    for (int qy = 0; qy < cs.H / 2; qy++)
        for (int qx = 0; qx < cs.W / 2; qx++) {
            int q[3] = {qx, qy, 0};
            rt::runQuad(laneMain, q);
        }
    rt::flushEmit();
    return 0;
}
