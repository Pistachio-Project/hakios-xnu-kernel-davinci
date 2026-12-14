; imageblock_wide, the AIR side: an explicit-imageblock kernel whose block is TALLER than its group, as CoreAnimation's
; variable_blur_* kernels use theirs (a 16x32 block for a 16x16 group; each thread writes two elements), as the LLVM IR a Metal
; compiler would emit for
;
;     struct Pixel { half4 c; };
;     kernel void imageblock_wide(imageblock<Pixel, imageblock_layout_explicit> block,
;                                 texture2d<half, access::write> out [[texture(0)]],
;                                 ushort2 tid [[thread_position_in_threadgroup]],
;                                 ushort2 tg  [[threadgroup_position_in_grid]])
;     {
;         block.data(tid)->c = half4(half(tid.x), half(tid.y), 0.5h, 1.0h);
;         block.data(tid + ushort2(0, 16))->c = half4(half(tid.x), half(tid.y + 16), 0.25h, 1.0h);
;         threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
;         if (tid.x == 0 && tid.y == 0)
;             block.slice(0).write(out, ushort2(tg.x * 16, tg.y * 32), 16x32 elements);
;     }
;
; The dispatch must set setImageblockWidth:16 height:32: the address of element (x, y) is (y * W + x) * 8 with W the block's
; width (here the group's too), the second write lands at row tid.y + 16 of a 32-row block, and the slice reads all 16 x 32.
; Hand-written, ours, MIT (the shape of the metadata is Apple's convention, as imageblock_copy's).
source_filename = "imageblock_wide"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

%"struct.metal::_imageblock_base" = type { ptr addrspace(4) }

declare ptr addrspace(4) @air.imageblock_data(<2 x i16>, i32, i16)
declare void @air.write_imageblock_slice_to_texture_2d.i16.v4f16(ptr addrspace(1), ptr addrspace(4), i1, <2 x i16>, <2 x i16>, <2 x i16>, i16, i1, i32)
declare void @air.wg.barrier(i32, i32, i32)

define void @imageblock_wide(%"struct.metal::_imageblock_base" %block, ptr addrspace(1) %out, <2 x i16> %tid, <2 x i16> %tg) local_unnamed_addr {
  %tx = extractelement <2 x i16> %tid, i64 0
  %ty = extractelement <2 x i16> %tid, i64 1
  %hx = uitofp i16 %tx to half
  %hy = uitofp i16 %ty to half
  %v0 = insertelement <4 x half> undef, half %hx, i32 0
  %v1 = insertelement <4 x half> %v0, half %hy, i32 1
  %v2 = insertelement <4 x half> %v1, half 0xH3800, i32 2
  %v3 = insertelement <4 x half> %v2, half 0xH3C00, i32 3
  %p = call ptr addrspace(4) @air.imageblock_data(<2 x i16> %tid, i32 0, i16 0)
  store <4 x half> %v3, ptr addrspace(4) %p, align 8
  %ty16 = add i16 %ty, 16
  %hy16 = uitofp i16 %ty16 to half
  %w0 = insertelement <4 x half> undef, half %hx, i32 0
  %w1 = insertelement <4 x half> %w0, half %hy16, i32 1
  %w2 = insertelement <4 x half> %w1, half 0xH3400, i32 2
  %w3 = insertelement <4 x half> %w2, half 0xH3C00, i32 3
  %c0 = insertelement <2 x i16> undef, i16 %tx, i64 0
  %c1 = insertelement <2 x i16> %c0, i16 %ty16, i64 1
  %pw = call ptr addrspace(4) @air.imageblock_data(<2 x i16> %c1, i32 0, i16 0)
  store <4 x half> %w3, ptr addrspace(4) %pw, align 8
  call void @air.wg.barrier(i32 8, i32 5, i32 1)
  %or = or i16 %tx, %ty
  %zero = icmp eq i16 %or, 0
  br i1 %zero, label %write, label %done

write:
  %p0 = call ptr addrspace(4) @air.imageblock_data(<2 x i16> zeroinitializer, i32 0, i16 0)
  %gx = extractelement <2 x i16> %tg, i64 0
  %gy = extractelement <2 x i16> %tg, i64 1
  %ox = shl i16 %gx, 4
  %oy = shl i16 %gy, 5
  %d0 = insertelement <2 x i16> undef, i16 %ox, i64 0
  %d1 = insertelement <2 x i16> %d0, i16 %oy, i64 1
  call void @air.write_imageblock_slice_to_texture_2d.i16.v4f16(ptr addrspace(1) %out, ptr addrspace(4) %p0, i1 true, <2 x i16> zeroinitializer, <2 x i16> <i16 16, i16 32>, <2 x i16> %d1, i16 0, i1 false, i32 2)
  br label %done

done:
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @imageblock_wide, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8}
!5 = !{i32 0, !"air.imageblock", !"explicit", !"air.imageblock_data_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"imageblock<Pixel, layout_explicit>", !"air.arg_name", !"block"}
!6 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<half, write>", !"air.arg_name", !"out"}
!7 = !{i32 2, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"ushort2", !"air.arg_name", !"tid"}
!8 = !{i32 3, !"air.threadgroup_position_in_grid", !"air.arg_type_name", !"ushort2", !"air.arg_name", !"tg"}
