; ModuleID = 'air'
source_filename = "product_by_row_bytes4"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.0.0"

%struct.Shape = type { i32, i32, i32, i32, i32, i32, float }

; Function Attrs: mustprogress nofree nosync nounwind
define void @product_by_row_bytes4(float addrspace(1)* nocapture noundef readonly "air-buffer-no-alias" %a, float addrspace(1)* nocapture noundef readonly "air-buffer-no-alias" %b, float addrspace(1)* nocapture noundef writeonly "air-buffer-no-alias" %c, %struct.Shape addrspace(2)* nocapture noundef readonly align 4 dereferenceable(28) "air-buffer-no-alias" %s, <2 x i32> noundef %gid) local_unnamed_addr #0 {
entry:
  %acc = alloca [8 x <4 x float>], align 16
  %0 = extractelement <2 x i32> %gid, i64 0
  %mul = shl i32 %0, 2
  %1 = extractelement <2 x i32> %gid, i64 1
  %mul1 = shl i32 %1, 3
  %add = or i32 %mul, 3
  %cols = getelementptr inbounds %struct.Shape, %struct.Shape addrspace(2)* %s, i64 0, i32 1
  %2 = load i32, i32 addrspace(2)* %cols, align 4, !tbaa !23, !alias.scope !29, !noalias !32
  %cmp.not = icmp ult i32 %add, %2
  br i1 %cmp.not, label %lor.lhs.false, label %cleanup

lor.lhs.false:                                    ; preds = %entry
  %add2 = or i32 %mul1, 7
  %rows = getelementptr inbounds %struct.Shape, %struct.Shape addrspace(2)* %s, i64 0, i32 0
  %3 = load i32, i32 addrspace(2)* %rows, align 4, !tbaa !36, !alias.scope !29, !noalias !32
  %cmp3.not = icmp ult i32 %add2, %3
  br i1 %cmp3.not, label %if.end, label %cleanup

if.end:                                           ; preds = %lor.lhs.false
  %4 = bitcast [8 x <4 x float>]* %acc to i8*
  call void @llvm.lifetime.start.p0i8(i64 128, i8* nonnull %4) #2
  br label %for.body

for.cond.cleanup:                                 ; preds = %for.body
  %idx.ext = zext i32 %mul to i64
  %add.ptr = getelementptr inbounds float, float addrspace(1)* %b, i64 %idx.ext
  %5 = bitcast float addrspace(1)* %a to i8 addrspace(1)*
  %a_row_bytes = getelementptr inbounds %struct.Shape, %struct.Shape addrspace(2)* %s, i64 0, i32 3
  %6 = load i32, i32 addrspace(2)* %a_row_bytes, align 4, !tbaa !37, !alias.scope !29, !noalias !32
  %mul5 = mul i32 %6, %mul1
  %idx.ext6 = zext i32 %mul5 to i64
  %add.ptr7 = getelementptr inbounds i8, i8 addrspace(1)* %5, i64 %idx.ext6
  %7 = bitcast i8 addrspace(1)* %add.ptr7 to float addrspace(1)*
  %inner = getelementptr inbounds %struct.Shape, %struct.Shape addrspace(2)* %s, i64 0, i32 2
  %8 = load i32, i32 addrspace(2)* %inner, align 4, !tbaa !38, !alias.scope !29, !noalias !32
  %cmp10.not175 = icmp ult i32 %8, 4
  br i1 %cmp10.not175, label %for.cond60.preheader, label %for.body11.lr.ph

for.body11.lr.ph:                                 ; preds = %for.cond.cleanup
  %b_row_bytes = getelementptr inbounds %struct.Shape, %struct.Shape addrspace(2)* %s, i64 0, i32 4
  %9 = load i32, i32 addrspace(2)* %b_row_bytes, align 4, !tbaa !39, !alias.scope !29, !noalias !32
  %idx.ext12 = zext i32 %9 to i64
  %mul15 = shl i32 %9, 1
  %idx.ext16 = zext i32 %mul15 to i64
  %mul19 = mul i32 %9, 3
  %idx.ext20 = zext i32 %mul19 to i64
  %mul53 = shl i32 %9, 2
  %idx.ext54 = zext i32 %mul53 to i64
  br label %for.body11

for.body:                                         ; preds = %for.body, %if.end
  %r.0173 = phi i32 [ 0, %if.end ], [ %inc, %for.body ]
  %idxprom = zext i32 %r.0173 to i64
  %arrayidx = getelementptr inbounds [8 x <4 x float>], [8 x <4 x float>]* %acc, i64 0, i64 %idxprom
  store <4 x float> zeroinitializer, <4 x float>* %arrayidx, align 16, !tbaa !40
  %inc = add nuw nsw i32 %r.0173, 1
  %exitcond.not = icmp eq i32 %inc, 8
  br i1 %exitcond.not, label %for.cond.cleanup, label %for.body, !llvm.loop !41

for.cond8.for.cond60.preheader_crit_edge:         ; preds = %for.cond.cleanup25
  %10 = bitcast i8 addrspace(1)* %add.ptr55 to float addrspace(1)*
  br label %for.cond60.preheader

for.cond60.preheader:                             ; preds = %for.cond8.for.cond60.preheader_crit_edge, %for.cond.cleanup
  %k.0.lcssa = phi i32 [ %add9178, %for.cond8.for.cond60.preheader_crit_edge ], [ 0, %for.cond.cleanup ]
  %ap.0.lcssa = phi float addrspace(1)* [ %add.ptr56, %for.cond8.for.cond60.preheader_crit_edge ], [ %7, %for.cond.cleanup ]
  %bp.0.lcssa = phi float addrspace(1)* [ %10, %for.cond8.for.cond60.preheader_crit_edge ], [ %add.ptr, %for.cond.cleanup ]
  %cmp62183 = icmp ult i32 %k.0.lcssa, %8
  br i1 %cmp62183, label %for.body63.lr.ph, label %for.end88

for.body63.lr.ph:                                 ; preds = %for.cond60.preheader
  %b_row_bytes82 = getelementptr inbounds %struct.Shape, %struct.Shape addrspace(2)* %s, i64 0, i32 4
  %11 = load i32, i32 addrspace(2)* %b_row_bytes82, align 4, !tbaa !39, !alias.scope !29, !noalias !32
  %idx.ext83 = zext i32 %11 to i64
  br label %for.body63

for.body11:                                       ; preds = %for.cond.cleanup25, %for.body11.lr.ph
  %add9178 = phi i32 [ 4, %for.body11.lr.ph ], [ %add9, %for.cond.cleanup25 ]
  %bp.0177 = phi float addrspace(1)* [ %add.ptr, %for.body11.lr.ph ], [ %22, %for.cond.cleanup25 ]
  %ap.0176 = phi float addrspace(1)* [ %7, %for.body11.lr.ph ], [ %add.ptr56, %for.cond.cleanup25 ]
  %12 = bitcast float addrspace(1)* %bp.0177 to i8 addrspace(1)*
  %13 = bitcast float addrspace(1)* %bp.0177 to <4 x float> addrspace(1)*
  %14 = load <4 x float>, <4 x float> addrspace(1)* %13, align 16, !tbaa !40, !alias.scope !43, !noalias !44
  %add.ptr13 = getelementptr inbounds i8, i8 addrspace(1)* %12, i64 %idx.ext12
  %15 = bitcast i8 addrspace(1)* %add.ptr13 to <4 x float> addrspace(1)*
  %16 = load <4 x float>, <4 x float> addrspace(1)* %15, align 16, !tbaa !40, !alias.scope !43, !noalias !44
  %add.ptr17 = getelementptr inbounds i8, i8 addrspace(1)* %12, i64 %idx.ext16
  %17 = bitcast i8 addrspace(1)* %add.ptr17 to <4 x float> addrspace(1)*
  %18 = load <4 x float>, <4 x float> addrspace(1)* %17, align 16, !tbaa !40, !alias.scope !43, !noalias !44
  %add.ptr21 = getelementptr inbounds i8, i8 addrspace(1)* %12, i64 %idx.ext20
  %19 = bitcast i8 addrspace(1)* %add.ptr21 to <4 x float> addrspace(1)*
  %20 = load <4 x float>, <4 x float> addrspace(1)* %19, align 16, !tbaa !40, !alias.scope !43, !noalias !44
  %21 = bitcast float addrspace(1)* %ap.0176 to i8 addrspace(1)*
  br label %for.body26

for.cond.cleanup25:                               ; preds = %for.body26
  %add.ptr55 = getelementptr inbounds i8, i8 addrspace(1)* %12, i64 %idx.ext54
  %22 = bitcast i8 addrspace(1)* %add.ptr55 to float addrspace(1)*
  %add.ptr56 = getelementptr inbounds float, float addrspace(1)* %ap.0176, i64 4
  %add9 = add nuw i32 %add9178, 4
  %cmp10.not = icmp ugt i32 %add9, %8
  br i1 %cmp10.not, label %for.cond8.for.cond60.preheader_crit_edge, label %for.body11, !llvm.loop !45

for.body26:                                       ; preds = %for.body26, %for.body11
  %r22.0174 = phi i32 [ 0, %for.body11 ], [ %inc50, %for.body26 ]
  %mul28 = mul i32 %r22.0174, %6
  %idx.ext29 = zext i32 %mul28 to i64
  %add.ptr30 = getelementptr inbounds i8, i8 addrspace(1)* %21, i64 %idx.ext29
  %23 = bitcast i8 addrspace(1)* %add.ptr30 to <4 x float> addrspace(1)*
  %24 = load <4 x float>, <4 x float> addrspace(1)* %23, align 16, !tbaa !40, !alias.scope !46, !noalias !47
  %splat.splat32 = shufflevector <4 x float> %24, <4 x float> poison, <4 x i32> zeroinitializer
  %mul33 = fmul fast <4 x float> %splat.splat32, %14
  %splat.splat35 = shufflevector <4 x float> %24, <4 x float> undef, <4 x i32> <i32 1, i32 1, i32 1, i32 1>
  %mul36 = fmul fast <4 x float> %splat.splat35, %16
  %splat.splat39 = shufflevector <4 x float> %24, <4 x float> undef, <4 x i32> <i32 2, i32 2, i32 2, i32 2>
  %mul40 = fmul fast <4 x float> %splat.splat39, %18
  %splat.splat43 = shufflevector <4 x float> %24, <4 x float> undef, <4 x i32> <i32 3, i32 3, i32 3, i32 3>
  %mul44 = fmul fast <4 x float> %splat.splat43, %20
  %idxprom46 = zext i32 %r22.0174 to i64
  %arrayidx47 = getelementptr inbounds [8 x <4 x float>], [8 x <4 x float>]* %acc, i64 0, i64 %idxprom46
  %25 = load <4 x float>, <4 x float>* %arrayidx47, align 16, !tbaa !40
  %add37 = fadd fast <4 x float> %mul36, %25
  %add41 = fadd fast <4 x float> %add37, %mul33
  %add45 = fadd fast <4 x float> %add41, %mul40
  %add48 = fadd fast <4 x float> %add45, %mul44
  store <4 x float> %add48, <4 x float>* %arrayidx47, align 16, !tbaa !40
  %inc50 = add nuw nsw i32 %r22.0174, 1
  %exitcond189.not = icmp eq i32 %inc50, 8
  br i1 %exitcond189.not, label %for.cond.cleanup25, label %for.body26, !llvm.loop !48

for.body63:                                       ; preds = %for.cond.cleanup67, %for.body63.lr.ph
  %bp.1186 = phi float addrspace(1)* [ %bp.0.lcssa, %for.body63.lr.ph ], [ %30, %for.cond.cleanup67 ]
  %ap.1185 = phi float addrspace(1)* [ %ap.0.lcssa, %for.body63.lr.ph ], [ %add.ptr85, %for.cond.cleanup67 ]
  %k.1184 = phi i32 [ %k.0.lcssa, %for.body63.lr.ph ], [ %inc87, %for.cond.cleanup67 ]
  %26 = bitcast float addrspace(1)* %bp.1186 to <4 x float> addrspace(1)*
  %27 = load <4 x float>, <4 x float> addrspace(1)* %26, align 16, !tbaa !40, !alias.scope !43, !noalias !44
  %28 = bitcast float addrspace(1)* %ap.1185 to i8 addrspace(1)*
  br label %for.body68

for.cond.cleanup67:                               ; preds = %for.body68
  %29 = bitcast float addrspace(1)* %bp.1186 to i8 addrspace(1)*
  %add.ptr84 = getelementptr inbounds i8, i8 addrspace(1)* %29, i64 %idx.ext83
  %30 = bitcast i8 addrspace(1)* %add.ptr84 to float addrspace(1)*
  %add.ptr85 = getelementptr inbounds float, float addrspace(1)* %ap.1185, i64 1
  %inc87 = add nuw i32 %k.1184, 1
  %exitcond191.not = icmp eq i32 %inc87, %8
  br i1 %exitcond191.not, label %for.end88, label %for.body63, !llvm.loop !49

for.body68:                                       ; preds = %for.body68, %for.body63
  %r64.0182 = phi i32 [ 0, %for.body63 ], [ %inc80, %for.body68 ]
  %mul70 = mul i32 %r64.0182, %6
  %idx.ext71 = zext i32 %mul70 to i64
  %add.ptr72 = getelementptr inbounds i8, i8 addrspace(1)* %28, i64 %idx.ext71
  %31 = bitcast i8 addrspace(1)* %add.ptr72 to float addrspace(1)*
  %32 = load float, float addrspace(1)* %31, align 4, !tbaa !50, !alias.scope !46, !noalias !47
  %splat.splatinsert73 = insertelement <4 x float> poison, float %32, i64 0
  %splat.splat74 = shufflevector <4 x float> %splat.splatinsert73, <4 x float> poison, <4 x i32> zeroinitializer
  %mul75 = fmul fast <4 x float> %splat.splat74, %27
  %idxprom76 = zext i32 %r64.0182 to i64
  %arrayidx77 = getelementptr inbounds [8 x <4 x float>], [8 x <4 x float>]* %acc, i64 0, i64 %idxprom76
  %33 = load <4 x float>, <4 x float>* %arrayidx77, align 16, !tbaa !40
  %add78 = fadd fast <4 x float> %mul75, %33
  store <4 x float> %add78, <4 x float>* %arrayidx77, align 16, !tbaa !40
  %inc80 = add nuw nsw i32 %r64.0182, 1
  %exitcond190.not = icmp eq i32 %inc80, 8
  br i1 %exitcond190.not, label %for.cond.cleanup67, label %for.body68, !llvm.loop !51

for.end88:                                        ; preds = %for.cond.cleanup67, %for.cond60.preheader
  %add.ptr90 = getelementptr inbounds float, float addrspace(1)* %c, i64 %idx.ext
  %34 = bitcast float addrspace(1)* %add.ptr90 to i8 addrspace(1)*
  %c_row_bytes = getelementptr inbounds %struct.Shape, %struct.Shape addrspace(2)* %s, i64 0, i32 5
  %35 = load i32, i32 addrspace(2)* %c_row_bytes, align 4, !tbaa !52, !alias.scope !29, !noalias !32
  %mul91 = mul i32 %35, %mul1
  %idx.ext92 = zext i32 %mul91 to i64
  %add.ptr93 = getelementptr inbounds i8, i8 addrspace(1)* %34, i64 %idx.ext92
  %alpha = getelementptr inbounds %struct.Shape, %struct.Shape addrspace(2)* %s, i64 0, i32 6
  %36 = load float, float addrspace(2)* %alpha, align 4, !tbaa !53, !alias.scope !29, !noalias !32
  %splat.splatinsert101 = insertelement <4 x float> poison, float %36, i64 0
  %splat.splat102 = shufflevector <4 x float> %splat.splatinsert101, <4 x float> poison, <4 x i32> zeroinitializer
  %idx.ext105 = zext i32 %35 to i64
  br label %for.body98

for.cond.cleanup97:                               ; preds = %for.body98
  call void @llvm.lifetime.end.p0i8(i64 128, i8* nonnull %4) #2
  br label %cleanup

for.body98:                                       ; preds = %for.body98, %for.end88
  %r94.0188 = phi i32 [ 0, %for.end88 ], [ %inc108, %for.body98 ]
  %cp.0187 = phi i8 addrspace(1)* [ %add.ptr93, %for.end88 ], [ %add.ptr106, %for.body98 ]
  %idxprom99 = zext i32 %r94.0188 to i64
  %arrayidx100 = getelementptr inbounds [8 x <4 x float>], [8 x <4 x float>]* %acc, i64 0, i64 %idxprom99
  %37 = load <4 x float>, <4 x float>* %arrayidx100, align 16, !tbaa !40
  %mul103 = fmul fast <4 x float> %37, %splat.splat102
  %38 = bitcast i8 addrspace(1)* %cp.0187 to <4 x float> addrspace(1)*
  store <4 x float> %mul103, <4 x float> addrspace(1)* %38, align 16, !tbaa !40, !alias.scope !54, !noalias !55
  %add.ptr106 = getelementptr inbounds i8, i8 addrspace(1)* %cp.0187, i64 %idx.ext105
  %inc108 = add nuw nsw i32 %r94.0188, 1
  %exitcond192.not = icmp eq i32 %inc108, 8
  br i1 %exitcond192.not, label %for.cond.cleanup97, label %for.body98, !llvm.loop !56

cleanup:                                          ; preds = %for.cond.cleanup97, %lor.lhs.false, %entry
  ret void
}

; Function Attrs: argmemonly nocallback nofree nosync nounwind willreturn
declare void @llvm.lifetime.end.p0i8(i64 immarg, i8* nocapture) #1

; Function Attrs: argmemonly nocallback nofree nosync nounwind willreturn
declare void @llvm.lifetime.start.p0i8(i64 immarg, i8* nocapture) #1

attributes #0 = { mustprogress nofree nosync nounwind "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="64" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #1 = { argmemonly nocallback nofree nosync nounwind willreturn }
attributes #2 = { nounwind }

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
!8 = !{!"Apple metal version 32023.921 (metalfe-32023.921.5)"}
!9 = !{i32 2, i32 9, i32 0}
!10 = !{!"Metal", i32 4, i32 0, i32 0}
!11 = !{!"air.compile.denorms_disable"}
!12 = !{!"air.compile.fast_math_enable"}
!13 = !{!"air.compile.framebuffer_fetch_enable"}
!14 = !{void (float addrspace(1)*, float addrspace(1)*, float addrspace(1)*, %struct.Shape addrspace(2)*, <2 x i32>)* @product_by_row_bytes4, !15, !16}
!15 = !{}
!16 = !{!17, !18, !19, !20, !22}
!17 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"a"}
!18 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b"}
!19 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"c"}
!20 = !{i32 3, !"air.buffer", !"air.buffer_size", i32 28, !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !21, !"air.arg_type_size", i32 28, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"Shape", !"air.arg_name", !"s"}
!21 = !{i32 0, i32 4, i32 0, !"uint", !"rows", i32 4, i32 4, i32 0, !"uint", !"cols", i32 8, i32 4, i32 0, !"uint", !"inner", i32 12, i32 4, i32 0, !"uint", !"a_row_bytes", i32 16, i32 4, i32 0, !"uint", !"b_row_bytes", i32 20, i32 4, i32 0, !"uint", !"c_row_bytes", i32 24, i32 4, i32 0, !"float", !"alpha"}
!22 = !{i32 4, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
!23 = !{!24, !25, i64 4}
!24 = !{!"_ZTS5Shape", !25, i64 0, !25, i64 4, !25, i64 8, !25, i64 12, !25, i64 16, !25, i64 20, !28, i64 24}
!25 = !{!"int", !26, i64 0}
!26 = !{!"omnipotent char", !27, i64 0}
!27 = !{!"Simple C++ TBAA"}
!28 = !{!"float", !26, i64 0}
!29 = !{!30}
!30 = distinct !{!30, !31, !"air-alias-scope-arg(3)"}
!31 = distinct !{!31, !"air-alias-scopes(product_by_row_bytes4)"}
!32 = !{!33, !34, !35}
!33 = distinct !{!33, !31, !"air-alias-scope-arg(0)"}
!34 = distinct !{!34, !31, !"air-alias-scope-arg(1)"}
!35 = distinct !{!35, !31, !"air-alias-scope-arg(2)"}
!36 = !{!24, !25, i64 0}
!37 = !{!24, !25, i64 12}
!38 = !{!24, !25, i64 8}
!39 = !{!24, !25, i64 16}
!40 = !{!26, !26, i64 0}
!41 = distinct !{!41, !42}
!42 = !{!"llvm.loop.mustprogress"}
!43 = !{!34}
!44 = !{!33, !35, !30}
!45 = distinct !{!45, !42}
!46 = !{!33}
!47 = !{!34, !35, !30}
!48 = distinct !{!48, !42}
!49 = distinct !{!49, !42}
!50 = !{!28, !28, i64 0}
!51 = distinct !{!51, !42}
!52 = !{!24, !25, i64 20}
!53 = !{!24, !28, i64 24}
!54 = !{!35}
!55 = !{!33, !34, !30}
!56 = distinct !{!56, !42}
