; tri_sincos_vs, a vertex function that calls sincos with an out parameter: the LLVM IR a Metal compiler emits for
;
;     vertex float4 tri_sincos_vs(constant float2 *pos [[buffer(0)]], constant float &angle [[buffer(1)]],
;                                 uint vid [[vertex_id]])
;     {
;       float c;
;       float s = sincos(angle, c);                 // air.fast_sincos.f32(x, ptr): returns sin, stores cos
;       float2 p = pos[vid];
;       return float4(p.x * c - p.y * s, p.x * s + p.y * c, 0.0, 1.0);   // [[position]]
;     }
;
; celosia::vertexShader of the iOS 27 hero wallpaper (MercuryPosterExtension) does exactly this and was refused with
; "a pointer where a number belongs (block 0, instruction 61, opcode 17)": opcode 17 is air_opcode AIR_OP_CALL, and the
; pointer is the alloca that takes the cosine. The shape here (alloca, air.fast_sincos.f32, load) is that module's.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the call and of the metadata is Apple's
; convention (tri_upos_vs.ll).
;
;   llvm-as tri_sincos_vs.ll -o tri_sincos_vs.bc

source_filename = "tri_upos_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <4 x float> @tri_sincos_vs(ptr addrspace(2) %pos, ptr addrspace(2) %angle, i32 %vid) local_unnamed_addr {
  %cs = alloca float, align 4
  %a = load float, ptr addrspace(2) %angle, align 4
  %s = call fast float @air.fast_sincos.f32(float %a, ptr nonnull writeonly %cs)
  %c = load float, ptr %cs, align 4
  %i = zext i32 %vid to i64
  %pp = getelementptr inbounds <2 x float>, ptr addrspace(2) %pos, i64 %i
  %xy = load <2 x float>, ptr addrspace(2) %pp, align 8
  %x = extractelement <2 x float> %xy, i32 0
  %y = extractelement <2 x float> %xy, i32 1
  %xc = fmul fast float %x, %c
  %ys = fmul fast float %y, %s
  %rx = fsub fast float %xc, %ys
  %xs = fmul fast float %x, %s
  %yc = fmul fast float %y, %c
  %ry = fadd fast float %xs, %yc
  %v0 = insertelement <4 x float> <float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>, float %rx, i32 0
  %v1 = insertelement <4 x float> %v0, float %ry, i32 1
  ret <4 x float> %v1
}

declare float @air.fast_sincos.f32(float, ptr writeonly) local_unnamed_addr

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_sincos_vs, !3, !5}
!3 = !{!4}
!4 = !{!"air.position", !"air.arg_type_name", !"float4"}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"float2", !"air.arg_name", !"pos"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"angle"}
!8 = !{i32 2, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
