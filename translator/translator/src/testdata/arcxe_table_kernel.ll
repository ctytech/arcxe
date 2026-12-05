; ModuleID = 'air'
source_filename = "k_table"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

%struct._visible_function_table_t = type opaque

; Function Attrs: convergent mustprogress nounwind
define void @k_table(%struct._visible_function_table_t addrspace(1)* nocapture readonly %table.coerce, float addrspace(1)* nocapture noundef writeonly "air-buffer-no-alias" %out, i32 noundef %tid) local_unnamed_addr #0 {
entry:
  %and = and i32 %tid, 1
  %0 = tail call i8* @air.get_function_pointer_visible_function_table(%struct._visible_function_table_t addrspace(1)* nocapture readonly %table.coerce, i32 %and) #3, !alias.scope !20, !noalias !23
  %1 = bitcast i8* %0 to float (float, float)*
  %2 = tail call fast float @air.convert.f.f32.u.i32(i32 %tid) #4
  %call1 = tail call fast float %1(float noundef %2, float noundef 3.000000e+00) #5
  %idxprom = zext i32 %tid to i64
  %arrayidx = getelementptr inbounds float, float addrspace(1)* %out, i64 %idxprom
  store float %call1, float addrspace(1)* %arrayidx, align 4, !tbaa !25, !alias.scope !23, !noalias !20
  ret void
}

; Function Attrs: mustprogress nofree nosync nounwind readnone willreturn
declare float @air.convert.f.f32.u.i32(i32) local_unnamed_addr #1

; Function Attrs: argmemonly mustprogress nofree nounwind readonly willreturn
declare i8* @air.get_function_pointer_visible_function_table(%struct._visible_function_table_t addrspace(1)* nocapture readonly, i32) local_unnamed_addr #2

attributes #0 = { convergent mustprogress nounwind "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="0" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #1 = { mustprogress nofree nosync nounwind readnone willreturn }
attributes #2 = { argmemonly mustprogress nofree nounwind readonly willreturn }
attributes #3 = { argmemonly nounwind readonly willreturn }
attributes #4 = { nounwind readnone willreturn }
attributes #5 = { convergent nobuiltin nounwind "no-builtins" }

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
!14 = !{void (%struct._visible_function_table_t addrspace(1)*, float addrspace(1)*, i32)* @k_table, !15, !16}
!15 = !{}
!16 = !{!17, !18, !19}
!17 = !{i32 0, !"air.visible_function_table", !"air.location_index", i32 1, i32 1, !"air.read", !"air.arg_type_name", !"visible_function_table", !"air.arg_name", !"table"}
!18 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!19 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
!20 = !{!21}
!21 = distinct !{!21, !22, !"air-alias-scope-arg(0)"}
!22 = distinct !{!22, !"air-alias-scopes(k_table)"}
!23 = !{!24}
!24 = distinct !{!24, !22, !"air-alias-scope-arg(1)"}
!25 = !{!26, !26, i64 0}
!26 = !{!"float", !27, i64 0}
!27 = !{!"omnipotent char", !28, i64 0}
!28 = !{!"Simple C++ TBAA"}
