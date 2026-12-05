; ModuleID = 'air'
source_filename = "f_union_rows"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

%struct.Uniform = type { <4 x float>, %union.anon }
%union.anon = type { %struct.anon }
%struct.anon = type { <4 x float>, <4 x half>, [8 x i8] }

; Function Attrs: mustprogress nofree norecurse nosync nounwind readnone willreturn
define <4 x half> @f_union_rows(<4 x float> %in.0, <4 x half> %in.1, %struct.Uniform addrspace(2)* nocapture noundef readonly align 16 dereferenceable(48) "air-buffer-no-alias" %u) local_unnamed_addr #0 {
entry:
  %0 = getelementptr inbounds %struct.Uniform, %struct.Uniform addrspace(2)* %u, i64 0, i32 1
  %arrayidx = bitcast %union.anon addrspace(2)* %0 to <4 x half> addrspace(2)*
  %1 = load <4 x half>, <4 x half> addrspace(2)* %arrayidx, align 16, !alias.scope !25
  %2 = shufflevector <4 x half> %1, <4 x half> poison, <3 x i32> <i32 0, i32 1, i32 2>
  %splat.splat = shufflevector <4 x half> %in.1, <4 x half> undef, <3 x i32> zeroinitializer
  %mul = fmul fast <3 x half> %2, %splat.splat
  %arrayidx4 = getelementptr inbounds %struct.Uniform, %struct.Uniform addrspace(2)* %u, i64 0, i32 1, i32 0, i32 0, i64 2
  %3 = bitcast float addrspace(2)* %arrayidx4 to <4 x half> addrspace(2)*
  %4 = load <4 x half>, <4 x half> addrspace(2)* %3, align 8, !alias.scope !25
  %5 = shufflevector <4 x half> %4, <4 x half> poison, <3 x i32> <i32 0, i32 1, i32 2>
  %splat.splat7 = shufflevector <4 x half> %in.1, <4 x half> undef, <3 x i32> <i32 1, i32 1, i32 1>
  %mul8 = fmul fast <3 x half> %5, %splat.splat7
  %add = fadd fast <3 x half> %mul8, %mul
  %6 = getelementptr inbounds %struct.Uniform, %struct.Uniform addrspace(2)* %u, i64 0, i32 1, i32 0, i32 1
  %7 = load <4 x half>, <4 x half> addrspace(2)* %6, align 16, !alias.scope !25
  %8 = shufflevector <4 x half> %7, <4 x half> poison, <3 x i32> <i32 0, i32 1, i32 2>
  %splat.splat14 = shufflevector <4 x half> %in.1, <4 x half> undef, <3 x i32> <i32 2, i32 2, i32 2>
  %mul15 = fmul fast <3 x half> %8, %splat.splat14
  %add16 = fadd fast <3 x half> %add, %mul15
  %vecinit = shufflevector <3 x half> %add16, <3 x half> poison, <4 x i32> <i32 0, i32 1, i32 2, i32 undef>
  %vecinit18 = shufflevector <4 x half> %vecinit, <4 x half> %in.1, <4 x i32> <i32 0, i32 1, i32 2, i32 7>
  ret <4 x half> %vecinit18
}

attributes #0 = { mustprogress nofree norecurse nosync nounwind readnone willreturn "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="128" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }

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
!14 = !{<4 x half> (<4 x float>, <4 x half>, %struct.Uniform addrspace(2)*)* @f_union_rows, !15, !17}
!15 = !{!16}
!16 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!17 = !{!18, !19, !20}
!18 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position", !"air.arg_unused"}
!19 = !{i32 1, !"air.fragment_input", !"generated(5colorDv4_Dh)", !"air.center", !"air.perspective", !"air.arg_type_name", !"half4", !"air.arg_name", !"color"}
!20 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 48, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !21, !"air.arg_type_size", i32 48, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"Uniform", !"air.arg_name", !"u"}
!21 = !{i32 0, i32 16, i32 0, !"float4", !"scale", !"air.struct_type_info", !22, i32 16, i32 32, i32 0, !"Uniform::(anonymous)", !""}
!22 = !{!"air.struct_type_info", !23, i32 0, i32 32, i32 0, !"Uniform::(unnamed)", !"gradient", !"air.struct_type_info", !24, i32 0, i32 24, i32 0, !"Uniform::(unnamed)", !"matrix"}
!23 = !{i32 0, i32 16, i32 0, !"float4", !"params", i32 16, i32 8, i32 0, !"half4", !"color"}
!24 = !{i32 0, i32 8, i32 3, !"half4", !"rows"}
!25 = !{!26}
!26 = distinct !{!26, !27, !"air-alias-scope-arg(2)"}
!27 = distinct !{!27, !"air-alias-scopes(f_union_rows)"}
