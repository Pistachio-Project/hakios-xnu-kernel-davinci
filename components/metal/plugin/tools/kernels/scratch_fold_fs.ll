; scratch_fold_fs.ll: tests promoteConstScratchToSsa after KnownBuffer folding.
; Branch chosen by buffer(0).x == 0 does a constant-offset store/load + sub-32-bit byte RMW on an alloca;
; the other branch indexes the same alloca dynamically so air_to_nir's scratch_to_words cannot promote it.

source_filename = "scratch_fold_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <4 x float> @scratch_fold_fs(ptr addrspace(2) %c) local_unnamed_addr {
entry:
  %arr = alloca [4 x i32], align 16
  %p0 = getelementptr inbounds [4 x i32], ptr %arr, i64 0, i64 0
  store i32 1065353216, ptr %p0, align 16
  %flag = load i32, ptr addrspace(2) %c, align 16
  %idx_p = getelementptr inbounds i32, ptr addrspace(2) %c, i64 1
  %idx = load i32, ptr addrspace(2) %idx_p, align 4
  %is_const = icmp eq i32 %flag, 0
  br i1 %is_const, label %taken, label %dyn

taken:
  ; sub-32-bit byte RMW + constant-offset load
  %p1 = getelementptr inbounds [4 x i32], ptr %arr, i64 0, i64 1
  store i32 1056964608, ptr %p1, align 4
  %bptr = getelementptr inbounds i8, ptr %p1, i64 1
  store i8 128, ptr %bptr, align 1
  %r0 = load i32, ptr %p0, align 16
  %r1 = load i32, ptr %p1, align 4
  %f0 = bitcast i32 %r0 to float
  %f1 = bitcast i32 %r1 to float
  %v0 = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %f0, i32 0
  %v1 = insertelement <4 x float> %v0, float %f1, i32 1
  ret <4 x float> %v1

dyn:
  %dp = getelementptr inbounds [4 x i32], ptr %arr, i64 0, i32 %idx
  store i32 %flag, ptr %dp, align 4
  %dr = load i32, ptr %dp, align 4
  %df = bitcast i32 %dr to float
  %dv = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %df, i32 0
  ret <4 x float> %dv
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @scratch_fold_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6}
!6 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
