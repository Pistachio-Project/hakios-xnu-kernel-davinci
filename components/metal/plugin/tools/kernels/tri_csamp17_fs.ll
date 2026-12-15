; tri_csamp17_fs, a fragment function with seventeen samplers of its own, sixteen of them the same: what a Metal
; compiler emits when one `constexpr sampler` is written in many inlined functions (RenderBox's uber_fragment declares
; fifteen, six distinct, past its two API samplers)
;
;     fragment float4 tri_csamp17_fs(Vary in [[stage_in]], texture2d<float> t [[texture(0)]])
;     {
;       constexpr sampler a(address::repeat, filter::nearest);     // sixteen globals of this state
;       constexpr sampler b(...);                                   // and one of another
;       return t.sample(a, uv) + ... + t.sample(b, uv);
;     }
;
; The front end gives one sampler index per distinct state word (air_to_nir.c plan_globals), so this is two samplers
; (0 and 1), not seventeen: the Adreno's sampler table holds sixteen, and index 16 was a refusal.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the globals and of the metadata is
; Apple's convention (tri_ctex_fs.ll).
;
;   llvm-as tri_csamp17_fs.ll -o tri_csamp17_fs.bc

source_filename = "tri_csamp17_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@__air_sampler_state.0 = internal addrspace(2) constant i64 34901797600493650, align 8
@__air_sampler_state.1 = internal addrspace(2) constant i64 34901797600493650, align 8
@__air_sampler_state.2 = internal addrspace(2) constant i64 34901797600493650, align 8
@__air_sampler_state.3 = internal addrspace(2) constant i64 34901797600493650, align 8
@__air_sampler_state.4 = internal addrspace(2) constant i64 34901797600493650, align 8
@__air_sampler_state.5 = internal addrspace(2) constant i64 34901797600493650, align 8
@__air_sampler_state.6 = internal addrspace(2) constant i64 34901797600493650, align 8
@__air_sampler_state.7 = internal addrspace(2) constant i64 34901797600493650, align 8
@__air_sampler_state.8 = internal addrspace(2) constant i64 34901797600493650, align 8
@__air_sampler_state.9 = internal addrspace(2) constant i64 34901797600493650, align 8
@__air_sampler_state.10 = internal addrspace(2) constant i64 34901797600493650, align 8
@__air_sampler_state.11 = internal addrspace(2) constant i64 34901797600493650, align 8
@__air_sampler_state.12 = internal addrspace(2) constant i64 34901797600493650, align 8
@__air_sampler_state.13 = internal addrspace(2) constant i64 34901797600493650, align 8
@__air_sampler_state.14 = internal addrspace(2) constant i64 34901797600493650, align 8
@__air_sampler_state.15 = internal addrspace(2) constant i64 34901797600493650, align 8
@__air_sampler_state.16 = internal addrspace(2) constant i64 34901797601036873, align 8

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define <4 x float> @tri_csamp17_fs(<4 x float> %color, ptr addrspace(1) %t) local_unnamed_addr {
  %uv0 = shufflevector <4 x float> %color, <4 x float> poison, <2 x i32> <i32 0, i32 1>
  %uv = fmul <2 x float> %uv0, %uv0
  %r0 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state.0, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v0 = extractvalue { <4 x float>, i8 } %r0, 0
  %r1 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state.1, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v1 = extractvalue { <4 x float>, i8 } %r1, 0
  %s1 = fadd <4 x float> %v0, %v1
  %r2 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state.2, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v2 = extractvalue { <4 x float>, i8 } %r2, 0
  %s2 = fadd <4 x float> %s1, %v2
  %r3 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state.3, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v3 = extractvalue { <4 x float>, i8 } %r3, 0
  %s3 = fadd <4 x float> %s2, %v3
  %r4 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state.4, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v4 = extractvalue { <4 x float>, i8 } %r4, 0
  %s4 = fadd <4 x float> %s3, %v4
  %r5 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state.5, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v5 = extractvalue { <4 x float>, i8 } %r5, 0
  %s5 = fadd <4 x float> %s4, %v5
  %r6 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state.6, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v6 = extractvalue { <4 x float>, i8 } %r6, 0
  %s6 = fadd <4 x float> %s5, %v6
  %r7 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state.7, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v7 = extractvalue { <4 x float>, i8 } %r7, 0
  %s7 = fadd <4 x float> %s6, %v7
  %r8 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state.8, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v8 = extractvalue { <4 x float>, i8 } %r8, 0
  %s8 = fadd <4 x float> %s7, %v8
  %r9 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state.9, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v9 = extractvalue { <4 x float>, i8 } %r9, 0
  %s9 = fadd <4 x float> %s8, %v9
  %r10 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state.10, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v10 = extractvalue { <4 x float>, i8 } %r10, 0
  %s10 = fadd <4 x float> %s9, %v10
  %r11 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state.11, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v11 = extractvalue { <4 x float>, i8 } %r11, 0
  %s11 = fadd <4 x float> %s10, %v11
  %r12 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state.12, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v12 = extractvalue { <4 x float>, i8 } %r12, 0
  %s12 = fadd <4 x float> %s11, %v12
  %r13 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state.13, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v13 = extractvalue { <4 x float>, i8 } %r13, 0
  %s13 = fadd <4 x float> %s12, %v13
  %r14 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state.14, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v14 = extractvalue { <4 x float>, i8 } %r14, 0
  %s14 = fadd <4 x float> %s13, %v14
  %r15 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state.15, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v15 = extractvalue { <4 x float>, i8 } %r15, 0
  %s15 = fadd <4 x float> %s14, %v15
  %r16 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state.16, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v16 = extractvalue { <4 x float>, i8 } %r16, 0
  %s16 = fadd <4 x float> %s15, %v16
  ret <4 x float> %s16
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}
!air.sampler_states = !{!10, !11, !12, !13, !14, !15, !16, !17, !18, !19, !20, !21, !22, !23, !24, !25, !26}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_csamp17_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7}
!6 = !{i32 0, !"air.fragment_input", !"generated(5colorDv4_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t"}
!10 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.0}
!11 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.1}
!12 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.2}
!13 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.3}
!14 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.4}
!15 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.5}
!16 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.6}
!17 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.7}
!18 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.8}
!19 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.9}
!20 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.10}
!21 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.11}
!22 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.12}
!23 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.13}
!24 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.14}
!25 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.15}
!26 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.16}
