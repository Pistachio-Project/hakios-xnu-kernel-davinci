; imageblock_oob, the AIR side: an explicit-imageblock kernel that stores to coordinates OUTSIDE its tile, as a kernel of
; CoreAnimation does when its threads run past the block (the same shape as imageblock_wide, with no slice):
;
;     block.data(ushort2(16, 0))->c = v;    // x == W of a 16x32 block: the old clamp wrapped it into row 1, element (0, 1)
;     block.data(ushort2(0, 32))->c = v;    // y == H: past the end
;     block.data(ushort2(-1, 0))->c = v;    // a negative i16: 65535 once widened
;     threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
;
; Each must land on the SPARE element (index W * H), never on a real one. Hand-written, ours, MIT.
source_filename = "imageblock_oob"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

%"struct.metal::_imageblock_base" = type { ptr addrspace(4) }

declare ptr addrspace(4) @air.imageblock_data(<2 x i16>, i32, i16)
declare void @air.wg.barrier(i32, i32, i32)

define void @imageblock_oob(%"struct.metal::_imageblock_base" %block, <2 x i16> %tid) local_unnamed_addr {
  %tx = extractelement <2 x i16> %tid, i64 0
  %hx = uitofp i16 %tx to half
  %v0 = insertelement <4 x half> undef, half %hx, i32 0
  %v1 = insertelement <4 x half> %v0, half 0xH3C00, i32 3
  %pa = call ptr addrspace(4) @air.imageblock_data(<2 x i16> <i16 16, i16 0>, i32 0, i16 0)
  store <4 x half> %v1, ptr addrspace(4) %pa, align 8
  %pb = call ptr addrspace(4) @air.imageblock_data(<2 x i16> <i16 0, i16 32>, i32 0, i16 0)
  store <4 x half> %v1, ptr addrspace(4) %pb, align 8
  %pc = call ptr addrspace(4) @air.imageblock_data(<2 x i16> <i16 -1, i16 0>, i32 0, i16 0)
  store <4 x half> %v1, ptr addrspace(4) %pc, align 8
  call void @air.wg.barrier(i32 8, i32 5, i32 1)
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @imageblock_oob, !3, !4}
!3 = !{}
!4 = !{!5, !7}
!5 = !{i32 0, !"air.imageblock", !"explicit", !"air.imageblock_data_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"imageblock<Pixel, layout_explicit>", !"air.arg_name", !"block"}
!7 = !{i32 1, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"ushort2", !"air.arg_name", !"tid"}
