; A fragment function that calls a function out of a visible function table, the shape of RenderBox's uber_fragment
; (behind its has_function_table constant, which gates the table argument: the node says so, and the front end does
; not take the argument for a resource until a read of the table is translated). The table is at [[buffer(3)]];
; the pixel's x, even or odd, picks entry 0 or 1, and the call is of the function that entry's handle names among
; the functions the pipeline links (vft_fn_a.ll: custom_fn, vft_fn_b.ll: custom_fn2). Hand-written, not Apple's.
;
;     fragment float4 vftFs(float4 pos [[position]],
;                           visible_function_table<float4(float2, float4)> table [[buffer(3)]]) {
;         return table[uint(pos.x) & 1](pos.xy, float4(0.5, 0.25, 0.125, 1.0));
;     }

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@has_function_table = internal addrspace(2) constant i8 1

declare ptr @air.get_function_pointer_visible_function_table(ptr addrspace(1), i32) local_unnamed_addr

define <{ <4 x float> }> @vftFs(<4 x float> %pos, ptr addrspace(1) %table) local_unnamed_addr {
  %xy = shufflevector <4 x float> %pos, <4 x float> undef, <2 x i32> <i32 0, i32 1>
  %x = extractelement <4 x float> %pos, i32 0
  %xi = fptoui float %x to i32
  %w = and i32 %xi, 1
  %fp = call ptr @air.get_function_pointer_visible_function_table(ptr addrspace(1) %table, i32 %w)
  %c = call <4 x float> %fp(<2 x float> %xy, <4 x float> <float 0.5, float 0.25, float 0.125, float 1.0>)
  %r = insertvalue <{ <4 x float> }> undef, <4 x float> %c, 0
  ret <{ <4 x float> }> %r
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @vftFs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!5 = !{!6, !7}
!6 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!7 = !{i32 1, !"air.function_constant", !8, !"air.visible_function_table", !"air.location_index", i32 3, i32 1, !"air.read", !"air.arg_type_name", !"visible_function_table", !"air.arg_name", !"table"}
!8 = !{ptr addrspace(2) @has_function_table, !"bool", !"has_function_table"}
