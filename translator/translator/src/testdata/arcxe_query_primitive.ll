; ModuleID = 'air'
source_filename = "k_query"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

%struct._primitive_acceleration_structure_t = type opaque
%struct._intersection_query_t = type opaque

; Function Attrs: nounwind
define void @k_query(%struct._primitive_acceleration_structure_t addrspace(1)* %as.coerce, <4 x float> addrspace(1)* nocapture noundef writeonly "air-buffer-no-alias" %out, i32 noundef %tid) local_unnamed_addr #0 {
entry:
  %0 = tail call fast float @air.convert.f.f32.u.i32(i32 %tid) #4
  %mul = fmul fast float %0, 0x3FB99999A0000000
  %vecinit2 = insertelement <3 x float> <float poison, float 0.000000e+00, float -1.000000e+00>, float %mul, i64 0
  %1 = tail call %struct._intersection_query_t* @air.allocate_intersection_query.triangle_data() #5
  tail call void @air.reset_intersection_query.triangle_data(%struct._intersection_query_t* %1, <3 x float> %vecinit2, <3 x float> <float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>, float 0.000000e+00, float 1.000000e+02, %struct._primitive_acceleration_structure_t addrspace(1)* readonly %as.coerce, i32 0, i32 0, i32 0, i32 0, i32 0, i32 3, i32 -1, i32 -1, i32 0, i1 false) #5
  br label %while.cond

while.cond:                                       ; preds = %while.cond, %entry
  %2 = tail call i1 @air.next_intersection_query.triangle_data(%struct._intersection_query_t* %1) #5
  br i1 %2, label %while.cond, label %while.end, !llvm.loop !20

while.end:                                        ; preds = %while.cond
  %3 = tail call i32 @air.get_committed_intersection_type_intersection_query.triangle_data(%struct._intersection_query_t* nocapture readonly %1) #6
  %cmp = icmp eq i32 %3, 0
  br i1 %cmp, label %cond.end, label %cond.false

cond.false:                                       ; preds = %while.end
  %4 = tail call fast float @air.get_committed_distance_intersection_query.triangle_data(%struct._intersection_query_t* nocapture readonly %1) #6
  %vecinit13 = insertelement <4 x float> <float poison, float 0.000000e+00, float 0.000000e+00, float poison>, float %4, i64 0
  %5 = tail call i32 @air.get_committed_primitive_id_intersection_query.triangle_data(%struct._intersection_query_t* nocapture readonly %1) #6
  %6 = tail call fast float @air.convert.f.f32.u.i32(i32 %5) #4
  %vecinit15 = insertelement <4 x float> %vecinit13, float %6, i64 3
  br label %cond.end

cond.end:                                         ; preds = %cond.false, %while.end
  %cond = phi fast <4 x float> [ %vecinit15, %cond.false ], [ <float -1.000000e+00, float -1.000000e+00, float -1.000000e+00, float -1.000000e+00>, %while.end ]
  %idxprom = zext i32 %tid to i64
  %arrayidx = getelementptr inbounds <4 x float>, <4 x float> addrspace(1)* %out, i64 %idxprom
  store <4 x float> %cond, <4 x float> addrspace(1)* %arrayidx, align 16, !tbaa !22, !alias.scope !25, !noalias !28
  tail call void @air.deallocate_intersection_query.triangle_data(%struct._intersection_query_t* %1) #5
  ret void
}

; Function Attrs: mustprogress nounwind willreturn
declare void @air.deallocate_intersection_query.triangle_data(%struct._intersection_query_t*) local_unnamed_addr #1

; Function Attrs: mustprogress nofree nosync nounwind readnone willreturn
declare float @air.convert.f.f32.u.i32(i32) local_unnamed_addr #2

; Function Attrs: argmemonly mustprogress nofree nounwind readonly willreturn
declare i32 @air.get_committed_primitive_id_intersection_query.triangle_data(%struct._intersection_query_t* nocapture readonly) local_unnamed_addr #3

; Function Attrs: argmemonly mustprogress nofree nounwind readonly willreturn
declare float @air.get_committed_distance_intersection_query.triangle_data(%struct._intersection_query_t* nocapture readonly) local_unnamed_addr #3

; Function Attrs: argmemonly mustprogress nofree nounwind readonly willreturn
declare i32 @air.get_committed_intersection_type_intersection_query.triangle_data(%struct._intersection_query_t* nocapture readonly) local_unnamed_addr #3

; Function Attrs: mustprogress nounwind willreturn
declare i1 @air.next_intersection_query.triangle_data(%struct._intersection_query_t*) local_unnamed_addr #1

; Function Attrs: mustprogress nounwind willreturn
declare void @air.reset_intersection_query.triangle_data(%struct._intersection_query_t*, <3 x float>, <3 x float>, float, float, %struct._primitive_acceleration_structure_t addrspace(1)* readonly, i32, i32, i32, i32, i32, i32, i32, i32, i32, i1) local_unnamed_addr #1

; Function Attrs: mustprogress nounwind willreturn
declare %struct._intersection_query_t* @air.allocate_intersection_query.triangle_data() local_unnamed_addr #1

attributes #0 = { nounwind "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="96" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #1 = { mustprogress nounwind willreturn }
attributes #2 = { mustprogress nofree nosync nounwind readnone willreturn }
attributes #3 = { argmemonly mustprogress nofree nounwind readonly willreturn }
attributes #4 = { nounwind readnone willreturn }
attributes #5 = { nounwind willreturn }
attributes #6 = { argmemonly nounwind readonly willreturn }

!llvm.module.flags = !{!0, !1, !2, !3, !4, !5, !6, !7}
!llvm.ident = !{!8}
!air.version = !{!9}
!air.language_version = !{!10}
!air.compile_options = !{!11, !12, !13}
!air.kernel = !{!14}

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
!14 = !{void (%struct._primitive_acceleration_structure_t addrspace(1)*, <4 x float> addrspace(1)*, i32)* @k_query, !15, !16}
!15 = !{}
!16 = !{!17, !18, !19}
!17 = !{i32 0, !"air.primitive_acceleration_structure", !"air.location_index", i32 1, i32 1, !"air.read", !"air.arg_type_name", !"acceleration_structure<>", !"air.arg_name", !"as"}
!18 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!19 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
!20 = distinct !{!20, !21}
!21 = !{!"llvm.loop.mustprogress"}
!22 = !{!23, !23, i64 0}
!23 = !{!"omnipotent char", !24, i64 0}
!24 = !{!"Simple C++ TBAA"}
!25 = !{!26}
!26 = distinct !{!26, !27, !"air-alias-scope-arg(1)"}
!27 = distinct !{!27, !"air-alias-scopes(k_query)"}
!28 = !{!29}
!29 = distinct !{!29, !27, !"air-alias-scope-arg(0)"}
