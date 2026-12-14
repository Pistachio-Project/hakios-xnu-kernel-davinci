; imageblock_static: imageblock_copy with a v4f32 element (16 bytes a thread) and a static threadgroup array, so the
; imageblock region starts past it (base 16, not 0). Every thread writes arr[x & 3] = 2.0; after the barrier thread (0,0)
; copies arr[0] into its element's z, so texel (0,0) is (0, 0, 2, 1) and any other (x, y, 0.5, 1).
source_filename = "imageblock_static"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

%"struct.metal::_imageblock_base" = type { ptr addrspace(4) }

declare ptr addrspace(4) @air.imageblock_data(<2 x i16>, i32, i16)
declare void @air.write_imageblock_slice_to_texture_2d.i16.v4f32(ptr addrspace(1), ptr addrspace(4), i1, <2 x i16>, <2 x i16>, <2 x i16>, i16, i1, i32)
declare void @air.wg.barrier(i32, i32, i32)

@arr = internal addrspace(3) global [4 x float] undef, align 4

define void @imageblock_static(%"struct.metal::_imageblock_base" %block, ptr addrspace(1) %out, <2 x i16> %tid, <2 x i16> %tg) local_unnamed_addr {
  %tx = extractelement <2 x i16> %tid, i64 0
  %ty = extractelement <2 x i16> %tid, i64 1
  %hx = uitofp i16 %tx to float
  %hy = uitofp i16 %ty to float
  %v0 = insertelement <4 x float> undef, float %hx, i32 0
  %v1 = insertelement <4 x float> %v0, float %hy, i32 1
  %v2 = insertelement <4 x float> %v1, float 5.000000e-01, i32 2
  %v3 = insertelement <4 x float> %v2, float 1.000000e+00, i32 3
  %p = call ptr addrspace(4) @air.imageblock_data(<2 x i16> %tid, i32 0, i16 0)
  store <4 x float> %v3, ptr addrspace(4) %p, align 16
  %ai = and i16 %tx, 3
  %aj = zext i16 %ai to i32
  %ap = getelementptr inbounds [4 x float], ptr addrspace(3) @arr, i32 0, i32 %aj
  store float 2.000000e+00, ptr addrspace(3) %ap, align 4
  call void @air.wg.barrier(i32 8, i32 5, i32 1)
  %or = or i16 %tx, %ty
  %zero = icmp eq i16 %or, 0
  br i1 %zero, label %write, label %done

write:
  %p0 = call ptr addrspace(4) @air.imageblock_data(<2 x i16> zeroinitializer, i32 0, i16 0)
  %a0 = getelementptr inbounds [4 x float], ptr addrspace(3) @arr, i32 0, i32 0
  %av = load float, ptr addrspace(3) %a0, align 4
  %pz = getelementptr inbounds float, ptr addrspace(4) %p0, i32 2
  store float %av, ptr addrspace(4) %pz, align 4
  %gx = extractelement <2 x i16> %tg, i64 0
  %gy = extractelement <2 x i16> %tg, i64 1
  %ox = shl i16 %gx, 3
  %oy = shl i16 %gy, 3
  %d0 = insertelement <2 x i16> undef, i16 %ox, i64 0
  %d1 = insertelement <2 x i16> %d0, i16 %oy, i64 1
  call void @air.write_imageblock_slice_to_texture_2d.i16.v4f32(ptr addrspace(1) %out, ptr addrspace(4) %p0, i1 true, <2 x i16> zeroinitializer, <2 x i16> splat (i16 8), <2 x i16> %d1, i16 0, i1 false, i32 2)
  br label %done

done:
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @imageblock_static, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8}
!5 = !{i32 0, !"air.imageblock", !"explicit", !"air.imageblock_data_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"imageblock<Pixel, layout_explicit>", !"air.arg_name", !"block"}
!6 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, write>", !"air.arg_name", !"out"}
!7 = !{i32 2, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"ushort2", !"air.arg_name", !"tid"}
!8 = !{i32 3, !"air.threadgroup_position_in_grid", !"air.arg_type_name", !"ushort2", !"air.arg_name", !"tg"}
