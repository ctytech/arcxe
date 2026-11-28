// ArcXe (2026-11-15): tests of this project's changes to how members of an argument buffer are translated
// (register_embedded_textures in this directory's mod.rs, lower_is_null_texture in air_calls/dispatch_texture.rs,
// meta::EmbeddedTexture::multisampled). Each fails without its change. The functions are as Apple's compiler writes
// them (metalfe-32023.921.5); their Metal source is given with each.

/// The words of a module.
fn words(spv: &[u8]) -> Vec<u32> {
    spv.chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect()
}

/// Every instruction of a module as (opcode, operands).
fn instructions(spv: &[u8]) -> Vec<(u32, Vec<u32>)> {
    let words = words(spv);
    let (mut at, mut out) = (5, Vec::new());
    while at < words.len() {
        let (op, len) = (words[at] & 0xffff, (words[at] >> 16) as usize);
        assert!(len > 0 && at + len <= words.len(), "a module that parses");
        out.push((op, words[at + 1..at + len].to_vec()));
        at += len;
    }
    out
}

/// The descriptor sets of the module's bound variables that are images or arrays of images (not buffers, not
/// samplers): (set, binding) of each.
fn image_bindings(spv: &[u8]) -> Vec<(u32, u32)> {
    let insts = instructions(spv);
    let mut images = std::collections::HashSet::new(); // image types and arrays of them
    let mut pointers = std::collections::HashMap::new(); // pointer type -> pointee
    let mut vars = Vec::new();
    let (mut sets, mut bindings) = (std::collections::HashMap::new(), std::collections::HashMap::new());
    for (op, a) in &insts {
        match *op {
            25 => {
                images.insert(a[0]);
            }
            28 | 29 if images.contains(&a[1]) => {
                images.insert(a[0]);
            }
            32 => {
                pointers.insert(a[0], a[2]);
            }
            59 => vars.push((a[1], a[0])),
            71 if a[1] == 34 => {
                sets.insert(a[0], a[2]);
            }
            71 if a[1] == 33 => {
                bindings.insert(a[0], a[2]);
            }
            _ => {}
        }
    }
    let mut out: Vec<(u32, u32)> = vars
        .iter()
        .filter(|(_, ty)| pointers.get(ty).is_some_and(|pointee| images.contains(pointee)))
        .filter_map(|(var, _)| Some((*sets.get(var)?, *bindings.get(var)?)))
        .collect();
    out.sort_unstable();
    out.dedup();
    out
}

fn translate(ir: &str, stage: crate::passes::Stage) -> Vec<u8> {
    crate::translate_native_no_retry_constructed_with_options(
        ir,
        stage,
        crate::passes::TransformOptions::default(),
    )
    .expect("the function translates")
}

// struct Tail { array<texture2d<float>, 3> texs [[id(0)]]; texture2d<float, access::write> dst [[id(3)]]; };
// kernel void t_tail(const device Tail &a [[buffer(0)]], uint2 gid [[thread_position_in_grid]])
// { a.dst.write(a.texs[gid.x % 3].read(uint2(0)), gid); }
const TAIL: &str = r#"
; ModuleID = 'air'
source_filename = "t_tail"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.0.0"

%struct.Tail = type { %"struct.metal::array", %"struct.metal::texture2d" }
%"struct.metal::array" = type { [3 x %"struct.metal::texture2d"] }
%"struct.metal::texture2d" = type { %struct._texture_2d_t addrspace(1)* }
%struct._texture_2d_t = type opaque
%struct._sampler_t = type opaque

; Function Attrs: mustprogress nounwind willreturn
define void @t_tail(%struct.Tail addrspace(1)* nocapture noundef readonly align 8 dereferenceable(32) "air-buffer-no-alias" %a, <2 x i32> noundef %gid) local_unnamed_addr #0 {
entry:
  %0 = extractelement <2 x i32> %gid, i64 0
  %rem = urem i32 %0, 3
  %conv = zext i32 %rem to i64
  %t.i4 = getelementptr inbounds %struct.Tail, %struct.Tail addrspace(1)* %a, i64 0, i32 0, i32 0, i64 %conv, i32 0
  %1 = load %struct._texture_2d_t addrspace(1)*, %struct._texture_2d_t addrspace(1)* addrspace(1)* %t.i4, align 8, !tbaa !22, !alias.scope !27
  %2 = tail call %struct._sampler_t addrspace(2)* @air.get_read_sampler() #4
  %3 = tail call { <4 x float>, i8 } @air.read_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture readonly %1, %struct._sampler_t addrspace(2)* %2, <2 x i32> zeroinitializer, <2 x i32> zeroinitializer, i32 0, i32 0) #5
  %4 = extractvalue { <4 x float>, i8 } %3, 0
  %t.i = getelementptr inbounds %struct.Tail, %struct.Tail addrspace(1)* %a, i64 0, i32 1, i32 0
  %5 = load %struct._texture_2d_t addrspace(1)*, %struct._texture_2d_t addrspace(1)* addrspace(1)* %t.i, align 8, !tbaa !30, !alias.scope !27
  tail call void @air.write_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture %5, <2 x i32> %gid, <4 x float> %4, i32 0, i32 2) #6
  ret void
}

; Function Attrs: argmemonly mustprogress nounwind willreturn
declare void @air.write_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture, <2 x i32>, <4 x float>, i32, i32) local_unnamed_addr #1

; Function Attrs: argmemonly mustprogress nofree nounwind readonly willreturn
declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture readonly, %struct._sampler_t addrspace(2)*, <2 x i32>, <2 x i32>, i32, i32) local_unnamed_addr #2

; Function Attrs: inaccessiblememonly mustprogress nofree nounwind readonly willreturn
declare %struct._sampler_t addrspace(2)* @air.get_read_sampler() local_unnamed_addr #3

attributes #0 = { mustprogress nounwind willreturn "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="128" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #1 = { argmemonly mustprogress nounwind willreturn }
attributes #2 = { argmemonly mustprogress nofree nounwind readonly willreturn }
attributes #3 = { inaccessiblememonly mustprogress nofree nounwind readonly willreturn }
attributes #4 = { inaccessiblememonly nounwind readonly willreturn }
attributes #5 = { argmemonly nounwind readonly willreturn }
attributes #6 = { argmemonly nounwind willreturn }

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
!14 = !{void (%struct.Tail addrspace(1)*, <2 x i32>)* @t_tail, !15, !16}
!15 = !{}
!16 = !{!17, !21}
!17 = !{i32 0, !"air.indirect_buffer", !"air.buffer_size", i32 32, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.struct_type_info", !18, !"air.arg_type_size", i32 32, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"Tail", !"air.arg_name", !"a"}
!18 = !{i32 0, i32 24, i32 0, !"array<texture2d<float, sample>, 3>", !"texs", !"air.indirect_argument", !19, i32 24, i32 8, i32 0, !"texture2d<float, write>", !"dst", !"air.indirect_argument", !20}
!19 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 3, !"air.sample", !"air.arg_type_name", !"array<texture2d<float, sample>, 3>", !"air.arg_name", !"texs"}
!20 = !{i32 1, !"air.texture", !"air.location_index", i32 3, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, write>", !"air.arg_name", !"dst"}
!21 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
!22 = !{!23, !24, i64 0}
!23 = !{!"_ZTSN5metal9texture2dIfLNS_6accessE0ELNS_16memory_coherenceE0EvEE", !24, i64 0}
!24 = !{!"__metal_texture_2d_t", !25, i64 0}
!25 = !{!"omnipotent char", !26, i64 0}
!26 = !{!"Simple C++ TBAA"}
!27 = !{!28}
!28 = distinct !{!28, !29, !"air-alias-scope-arg(0)"}
!29 = distinct !{!29, !"air-alias-scopes(t_tail)"}
!30 = !{!31, !24, i64 0}
!31 = !{!"_ZTSN5metal9texture2dIfLNS_6accessE2ELNS_16memory_coherenceE0EvEE", !24, i64 0}
"#;

#[test]
fn an_array_of_textures_and_a_written_texture_in_an_argument_buffer_go_through_the_heap() {
    // as the translator came: both are bindings of the kernel's own set (the texture band, the written band)
    let own = image_bindings(&translate(TAIL, crate::passes::Stage::Kernel));
    assert!(
        own.iter().all(|(set, _)| *set == crate::reflect::RESOURCE_DESCRIPTOR_SET) && own.len() == 2,
        "{own:?}"
    );
    let spv = crate::with_argument_buffer_members_from_heap(|| translate(TAIL, crate::passes::Stage::Kernel));
    // the heap of sampled textures (set 2, binding 0) and that of written textures (set 2, binding 2), and no
    // image in the kernel's own set for a driver to fill from the buffer's bytes
    assert_eq!(
        image_bindings(&spv),
        vec![
            (crate::reflect::BINDLESS_HEAP_SET, crate::reflect::BINDLESS_HEAP_BINDING),
            (crate::reflect::BINDLESS_HEAP_SET, crate::reflect::BINDLESS_STORAGE_BINDING),
        ],
        "{}",
        crate::disassemble(&spv).unwrap_or_default()
    );
}

// struct Maybe { texture2d<float> tex [[id(0)]]; };
// fragment float4 t_null(VOut in [[stage_in]], const device Maybe &m [[buffer(0)]])
// { if (is_null_texture(m.tex)) return float4(1.0, 0.0, 0.0, 1.0); return m.tex.read(uint2(0)); }
const NULL: &str = r#"
; ModuleID = 'air'
source_filename = "t_null"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.0.0"

%struct.Maybe = type { %"struct.metal::texture2d" }
%"struct.metal::texture2d" = type { %struct._texture_2d_t addrspace(1)* }
%struct._texture_2d_t = type opaque
%struct._sampler_t = type opaque

; Function Attrs: mustprogress nofree nounwind readonly willreturn
define <4 x float> @t_null(<4 x float> %in.0, <2 x float> %in.1, %struct.Maybe addrspace(1)* nocapture noundef readonly align 8 dereferenceable(8) "air-buffer-no-alias" %m) local_unnamed_addr #0 {
entry:
  %agg.tmp.sroa.0.0..sroa_idx = getelementptr inbounds %struct.Maybe, %struct.Maybe addrspace(1)* %m, i64 0, i32 0, i32 0
  %agg.tmp.sroa.0.0.copyload = load %struct._texture_2d_t addrspace(1)*, %struct._texture_2d_t addrspace(1)* addrspace(1)* %agg.tmp.sroa.0.0..sroa_idx, align 8, !alias.scope !23
  %0 = tail call i1 @air.is_null_texture_2d(%struct._texture_2d_t addrspace(1)* nocapture readonly %agg.tmp.sroa.0.0.copyload) #3
  br i1 %0, label %return, label %if.end

if.end:                                           ; preds = %entry
  %1 = tail call %struct._sampler_t addrspace(2)* @air.get_read_sampler() #4
  %2 = tail call { <4 x float>, i8 } @air.read_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture readonly %agg.tmp.sroa.0.0.copyload, %struct._sampler_t addrspace(2)* %1, <2 x i32> zeroinitializer, <2 x i32> zeroinitializer, i32 0, i32 0) #3
  %3 = extractvalue { <4 x float>, i8 } %2, 0
  br label %return

return:                                           ; preds = %if.end, %entry
  %retval.0 = phi <4 x float> [ %3, %if.end ], [ <float 1.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>, %entry ]
  ret <4 x float> %retval.0
}

; Function Attrs: argmemonly mustprogress nofree nounwind readonly willreturn
declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture readonly, %struct._sampler_t addrspace(2)*, <2 x i32>, <2 x i32>, i32, i32) local_unnamed_addr #1

; Function Attrs: inaccessiblememonly mustprogress nofree nounwind readonly willreturn
declare %struct._sampler_t addrspace(2)* @air.get_read_sampler() local_unnamed_addr #2

; Function Attrs: argmemonly mustprogress nofree nounwind readonly willreturn
declare i1 @air.is_null_texture_2d(%struct._texture_2d_t addrspace(1)* nocapture readonly) local_unnamed_addr #1

attributes #0 = { mustprogress nofree nounwind readonly willreturn "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="128" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #1 = { argmemonly mustprogress nofree nounwind readonly willreturn }
attributes #2 = { inaccessiblememonly mustprogress nofree nounwind readonly willreturn }
attributes #3 = { argmemonly nounwind readonly willreturn }
attributes #4 = { inaccessiblememonly nounwind readonly willreturn }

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
!8 = !{!"Apple metal version 32023.921 (metalfe-32023.921.5)"}
!9 = !{i32 2, i32 9, i32 0}
!10 = !{!"Metal", i32 4, i32 0, i32 0}
!11 = !{!"air.compile.denorms_disable"}
!12 = !{!"air.compile.fast_math_enable"}
!13 = !{!"air.compile.framebuffer_fetch_enable"}
!14 = !{<4 x float> (<4 x float>, <2 x float>, %struct.Maybe addrspace(1)*)* @t_null, !15, !17}
!15 = !{!16}
!16 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!17 = !{!18, !19, !20}
!18 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position", !"air.arg_unused"}
!19 = !{i32 1, !"air.fragment_input", !"generated(2uvDv2_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv", !"air.arg_unused"}
!20 = !{i32 2, !"air.indirect_buffer", !"air.buffer_size", i32 8, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.struct_type_info", !21, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"Maybe", !"air.arg_name", !"m"}
!21 = !{i32 0, i32 8, i32 0, !"texture2d<float, sample>", !"tex", !"air.indirect_argument", !22}
!22 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"tex"}
!23 = !{!24}
!24 = distinct !{!24, !25, !"air-alias-scope-arg(2)"}
!25 = distinct !{!25, !"air-alias-scopes(t_null)"}
"#;

#[test]
fn is_null_texture_of_an_argument_buffer_member_is_asked_when_the_shader_runs() {
    let spv = translate(NULL, crate::passes::Stage::Fragment);
    // a branch or a select on a value: with the answer a constant "no", the function had neither
    let decided = instructions(&spv)
        .iter()
        .filter(|(op, _)| *op == 250 || *op == 169)
        .count();
    // (one select is the slot's own: a slot of 0 is sent to the empty texture when the caps say so; by default not)
    assert!(
        decided > 0,
        "nothing depends on whether the texture is null:\n{}",
        crate::disassemble(&spv).unwrap_or_default()
    );
}

// struct Ms { texture2d_ms<float> samples [[id(0)]]; };
// fragment float4 t_ms(VOut in [[stage_in]], const device Ms &k [[buffer(0)]])
// { return k.samples.read(uint2(0, 0), 1); }
const MS: &str = r#"
; ModuleID = 'air'
source_filename = "t_ms"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.0.0"

%struct.Ms = type { %"struct.metal::texture2d_ms" }
%"struct.metal::texture2d_ms" = type { %struct._texture_2d_ms_t addrspace(1)* }
%struct._texture_2d_ms_t = type opaque
%struct._sampler_t = type opaque

; Function Attrs: mustprogress nofree nounwind readonly willreturn
define <4 x float> @t_ms(<4 x float> %in.0, <2 x float> %in.1, %struct.Ms addrspace(1)* nocapture noundef readonly align 8 dereferenceable(8) "air-buffer-no-alias" %k) local_unnamed_addr #0 {
entry:
  %t.i = getelementptr inbounds %struct.Ms, %struct.Ms addrspace(1)* %k, i64 0, i32 0, i32 0
  %0 = load %struct._texture_2d_ms_t addrspace(1)*, %struct._texture_2d_ms_t addrspace(1)* addrspace(1)* %t.i, align 8, !tbaa !23, !alias.scope !28
  %1 = tail call %struct._sampler_t addrspace(2)* @air.get_read_sampler() #3
  %2 = tail call { <4 x float>, i8 } @air.read_texture_2d_ms.v4f32(%struct._texture_2d_ms_t addrspace(1)* nocapture readonly %0, %struct._sampler_t addrspace(2)* %1, <2 x i32> zeroinitializer, i32 1, i32 1) #4
  %3 = extractvalue { <4 x float>, i8 } %2, 0
  ret <4 x float> %3
}

; Function Attrs: argmemonly mustprogress nofree nounwind readonly willreturn
declare { <4 x float>, i8 } @air.read_texture_2d_ms.v4f32(%struct._texture_2d_ms_t addrspace(1)* nocapture readonly, %struct._sampler_t addrspace(2)*, <2 x i32>, i32, i32) local_unnamed_addr #1

; Function Attrs: inaccessiblememonly mustprogress nofree nounwind readonly willreturn
declare %struct._sampler_t addrspace(2)* @air.get_read_sampler() local_unnamed_addr #2

attributes #0 = { mustprogress nofree nounwind readonly willreturn "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="128" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #1 = { argmemonly mustprogress nofree nounwind readonly willreturn }
attributes #2 = { inaccessiblememonly mustprogress nofree nounwind readonly willreturn }
attributes #3 = { inaccessiblememonly nounwind readonly willreturn }
attributes #4 = { argmemonly nounwind readonly willreturn }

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
!8 = !{!"Apple metal version 32023.921 (metalfe-32023.921.5)"}
!9 = !{i32 2, i32 9, i32 0}
!10 = !{!"Metal", i32 4, i32 0, i32 0}
!11 = !{!"air.compile.denorms_disable"}
!12 = !{!"air.compile.fast_math_enable"}
!13 = !{!"air.compile.framebuffer_fetch_enable"}
!14 = !{<4 x float> (<4 x float>, <2 x float>, %struct.Ms addrspace(1)*)* @t_ms, !15, !17}
!15 = !{!16}
!16 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!17 = !{!18, !19, !20}
!18 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position", !"air.arg_unused"}
!19 = !{i32 1, !"air.fragment_input", !"generated(2uvDv2_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv", !"air.arg_unused"}
!20 = !{i32 2, !"air.indirect_buffer", !"air.buffer_size", i32 8, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.struct_type_info", !21, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"Ms", !"air.arg_name", !"k"}
!21 = !{i32 0, i32 8, i32 0, !"texture2d_ms<float, read>", !"samples", !"air.indirect_argument", !22}
!22 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d_ms<float, read>", !"air.arg_name", !"samples"}
!23 = !{!24, !25, i64 0}
!24 = !{!"_ZTSN5metal12texture2d_msIfLNS_6accessE1ELNS_16memory_coherenceE0EvEE", !25, i64 0}
!25 = !{!"__metal_texture_2d_ms_t", !26, i64 0}
!26 = !{!"omnipotent char", !27, i64 0}
!27 = !{!"Simple C++ TBAA"}
!28 = !{!29}
!29 = distinct !{!29, !30, !"air-alias-scope-arg(2)"}
!30 = distinct !{!30, !"air-alias-scopes(t_ms)"}
"#;

#[test]
fn a_multisampled_texture_in_an_argument_buffer_is_declared_multisampled() {
    let spv = translate(MS, crate::passes::Stage::Fragment);
    let insts = instructions(&spv);
    // OpTypeImage: result, sampled type, dim, depth, arrayed, multisampled, ...
    assert!(
        insts.iter().any(|(op, a)| *op == 25 && a[5] == 1),
        "no multisampled image type:\n{}",
        crate::disassemble(&spv).unwrap_or_default()
    );
    // OpImageFetch with the image operand Sample (0x40), not Lod (0x2)
    assert!(
        insts.iter().any(|(op, a)| *op == 95 && a.get(4) == Some(&0x40)),
        "the read is not a read of a sample:\n{}",
        crate::disassemble(&spv).unwrap_or_default()
    );
}
