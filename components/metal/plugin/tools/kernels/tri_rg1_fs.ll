; tri_rg1_fs, a fragment function that writes a float2 to [[color(1)]] and nothing else: the
; LLVM IR a Metal compiler would emit for
;
;     fragment float2 tri_rg1_fs() [[color(1)]] { return float2(0, -1); }
;
; which is the shape of RenderBox's path_interior / path_distance coverage output (an RG32Float
; target blended ADD / MAX). RB_RENDER_COMPONENTS names all four components of a target a
; stage writes, so the registers after the two the shader wrote are read by the RB (and by a
; blend factor that names the source alpha): the stage must leave them defined.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the
; metadata (one air.render_target, at index 1) is Apple's convention.

source_filename = "tri_rg1_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <2 x float> @tri_rg1_fs() local_unnamed_addr {
  ret <2 x float> <float 0.000000e+00, float -1.000000e+00>
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_rg1_fs, !3, !6}
!3 = !{!5}
!5 = !{!"air.render_target", i32 1, i32 0, !"air.arg_type_name", !"float2"}
!6 = !{}
