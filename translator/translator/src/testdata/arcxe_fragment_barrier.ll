; ModuleID = 'air'
source_filename = "fs_count_barrier"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

%struct._texture_2d_t = type opaque
%struct._sampler_t = type opaque

; Function Attrs: convergent mustprogress nounwind willreturn
define void @fs_count_barrier(<4 x float> %in.0, %struct._texture_2d_t addrspace(1)* %counts.coerce) local_unnamed_addr #0 {
entry:
  %0 = shufflevector <4 x float> %in.0, <4 x float> poison, <2 x i32> <i32 0, i32 1>
  %1 = tail call <2 x i32> @air.convert.u.v2i32.f.v2f32(<2 x float> %0) #6
  %2 = tail call %struct._sampler_t addrspace(2)* @air.get_read_sampler() #7
  %3 = tail call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(%struct._texture_2d_t addrspace(1)* nocapture readonly %counts.coerce, %struct._sampler_t addrspace(2)* %2, <2 x i32> %1, <2 x i32> zeroinitializer, i32 0, i32 3) #8
  %4 = extractvalue { <4 x i32>, i8 } %3, 0
  %5 = extractelement <4 x i32> %4, i64 0
  tail call void @air.simdgroup.barrier(i32 4, i32 5, i32 4) #9
  %mul = mul i32 %5, 3
  %add = add i32 %mul, 1
  %vecinit4 = insertelement <4 x i32> <i32 poison, i32 0, i32 0, i32 0>, i32 %add, i64 0
  tail call void @air.write_texture_2d.u.v4i32(%struct._texture_2d_t addrspace(1)* nocapture %counts.coerce, <2 x i32> %1, <4 x i32> %vecinit4, i32 0, i32 3) #10, !alias.scope !19
  tail call void @air.simdgroup.barrier(i32 4, i32 5, i32 4) #9
  ret void
}

; Function Attrs: convergent mustprogress nounwind willreturn
declare void @air.simdgroup.barrier(i32, i32, i32) local_unnamed_addr #1

; Function Attrs: argmemonly mustprogress nounwind willreturn
declare void @air.write_texture_2d.u.v4i32(%struct._texture_2d_t addrspace(1)* nocapture, <2 x i32>, <4 x i32>, i32, i32) local_unnamed_addr #2

; Function Attrs: argmemonly mustprogress nofree nounwind readonly willreturn
declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(%struct._texture_2d_t addrspace(1)* nocapture readonly, %struct._sampler_t addrspace(2)*, <2 x i32>, <2 x i32>, i32, i32) local_unnamed_addr #3

; Function Attrs: inaccessiblememonly mustprogress nofree nounwind readonly willreturn
declare %struct._sampler_t addrspace(2)* @air.get_read_sampler() local_unnamed_addr #4

; Function Attrs: mustprogress nofree nosync nounwind readnone willreturn
declare <2 x i32> @air.convert.u.v2i32.f.v2f32(<2 x float>) local_unnamed_addr #5

attributes #0 = { convergent mustprogress nounwind willreturn "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="128" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #1 = { convergent mustprogress nounwind willreturn }
attributes #2 = { argmemonly mustprogress nounwind willreturn }
attributes #3 = { argmemonly mustprogress nofree nounwind readonly willreturn }
attributes #4 = { inaccessiblememonly mustprogress nofree nounwind readonly willreturn }
attributes #5 = { mustprogress nofree nosync nounwind readnone willreturn }
attributes #6 = { nounwind readnone willreturn }
attributes #7 = { inaccessiblememonly nounwind readonly willreturn }
attributes #8 = { argmemonly nounwind readonly willreturn }
attributes #9 = { convergent nounwind willreturn }
attributes #10 = { argmemonly nounwind willreturn }

!llvm.module.flags = !{!0, !1, !2, !3, !4, !5, !6, !7}
!llvm.ident = !{!8}
!air.version = !{!9}
!air.language_version = !{!10}
!air.compile_options = !{!11, !12, !13}
!air.fragment = !{!14}

!0 = !{i32 1, !"wchar_size", i32 4}
!1 = !{i32 7, !"frame-pointer", i32 2}
!2 = !{i32 7, !"air.max_device_buffers", i32 31}
!3 = !{i32 7, !"air.max_constant_buffers", i32 31}
!4 = !{i32 7, !"air.max_threadgroup_buffers", i32 31}
!5 = !{i32 7, !"air.max_textures", i32 128}
!6 = !{i32 7, !"air.max_read_write_textures", i32 8}
!7 = !{i32 7, !"air.max_samplers", i32 16}
!8 = !{!"Apple metal version 32023.922 (metalfe-32023.922.4)"}
!9 = !{i32 2, i32 9, i32 0}
!10 = !{!"Metal", i32 4, i32 0, i32 0}
!11 = !{!"air.compile.denorms_disable"}
!12 = !{!"air.compile.fast_math_enable"}
!13 = !{!"air.compile.framebuffer_fetch_enable"}
!14 = !{void (<4 x float>, %struct._texture_2d_t addrspace(1)*)* @fs_count_barrier, !15, !16}
!15 = !{}
!16 = !{!17, !18}
!17 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!18 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.raster_order_group", i32 0, !"air.arg_type_name", !"texture2d<uint, read_write>", !"air.arg_name", !"counts"}
!19 = !{!20}
!20 = distinct !{!20, !21, !"air-alias-scope-textures"}
!21 = distinct !{!21, !"air-alias-scopes(fs_count_barrier)"}
