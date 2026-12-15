; A fragment function that hands a visible function it only declares (custom_fn, linked by name at pipeline time, as in
; linked_fs.ll) to another function as a function pointer, which calls through it: RenderBox's custom_effect_color
; does so with custom_fn. The pixel at (0, 0) of the linked_fs.ll pipeline: 0.5 0.25 0.125 0.5. Hand-written.
;
;     float4 apply(float4 (*f)(float2, float4), float2 p) { return f(p, float4(0.5, 0.25, 0.125, 1.0)); }
;     fragment float4 fnptrFs(float4 pos [[position]]) { return apply(custom_fn, pos.xy); }

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define internal <4 x float> @apply(ptr %f, <2 x float> %p) {
  %c = call <4 x float> %f(<2 x float> %p, <4 x float> <float 0.5, float 0.25, float 0.125, float 1.0>)
  ret <4 x float> %c
}

define <{ <4 x float> }> @fnptrFs(<4 x float> %pos) local_unnamed_addr {
  %xy = shufflevector <4 x float> %pos, <4 x float> undef, <2 x i32> <i32 0, i32 1>
  %c = call <4 x float> @apply(ptr @custom_fn.MTL_VISIBLE_FN_REF, <2 x float> %xy)
  %r = insertvalue <{ <4 x float> }> undef, <4 x float> %c, 0
  ret <{ <4 x float> }> %r
}

declare <4 x float> @custom_fn.MTL_VISIBLE_FN_REF(<2 x float>, <4 x float>) local_unnamed_addr section "air.externally_defined"

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}
!air.visible_function_references = !{!7}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @fnptrFs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!5 = !{!6}
!6 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!7 = !{!"air.visible_function_reference", ptr @custom_fn.MTL_VISIBLE_FN_REF, !"custom_fn"}
