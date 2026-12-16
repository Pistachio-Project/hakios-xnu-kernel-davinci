; half_math_fs, a fragment function whose arithmetic is half and 16-bit integer, for the metal_f32 knob (a stage compiled with
; HAKIOS_METAL_F32=1 has no half register): the LLVM IR a Metal compiler would emit for
;
;     fragment half4 half_math_fs(float4 color [[stage_in]])
;     {
;       half a = half(color.x), b = half(color.y);
;       half c = a * b + half(0.25h);
;       half d = c > half(0.5h) ? c - b : c * a;
;       ushort n = ushort(color.z * 255.0f) + 7;
;       return half4(c, d, half(n) * half(0.00392h), 1);
;     }
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata is Apple's convention.

source_filename = "half_math_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <4 x half> @half_math_fs(<4 x float> %color) local_unnamed_addr {
  %x = extractelement <4 x float> %color, i32 0
  %y = extractelement <4 x float> %color, i32 1
  %z = extractelement <4 x float> %color, i32 2
  %a = fptrunc float %x to half
  %b = fptrunc float %y to half
  %ab = fmul half %a, %b
  %c = fadd half %ab, 0xH3400
  %gt = fcmp ogt half %c, 0xH3800
  %cb = fsub half %c, %b
  %ca = fmul half %c, %a
  %d = select i1 %gt, half %cb, half %ca
  %zs = fmul float %z, 2.550000e+02
  %zi = fptoui float %zs to i16
  %n = add i16 %zi, 7
  %nh = uitofp i16 %n to half
  %e = fmul half %nh, 0xH1C04
  %v0 = insertelement <4 x half> <half 0.0, half 0.0, half 0.0, half 1.0>, half %c, i32 0
  %v1 = insertelement <4 x half> %v0, half %d, i32 1
  %v2 = insertelement <4 x half> %v1, half %e, i32 2
  ret <4 x half> %v2
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @half_math_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!5 = !{!6}
!6 = !{i32 0, !"air.fragment_input", !"generated(5colorDv4_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
