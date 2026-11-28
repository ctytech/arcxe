//! ArcXe (2026-11-15): a pointer to a scalar that is stepped by BYTES and then read or written as the same scalar.
//!
//! Metal Performance Shaders' matrix kernels address a matrix of floats by its row bytes:
//!
//! ```text
//! %38 = getelementptr inbounds float, float addrspace(1)* %37, i64 %24      ; the column, in floats
//! %39 = bitcast float addrspace(1)* %38 to i8 addrspace(1)*
//! %44 = getelementptr inbounds i8, i8 addrspace(1)* %39, i64 %43            ; row * rowBytes, in bytes
//! %46 = bitcast i8 addrspace(1)* %44 to float addrspace(1)*
//! %47 = load float, float addrspace(1)* %46, align 4
//! ```
//!
//! The emitter took the byte step for a step in elements of the buffer (the buffer is an array of floats), so the
//! load read `column + row * rowBytes` floats in, and as four separate "bytes" at that: a module that validated and
//! read the wrong memory (MPSMatrixSum gave zeroes, MPSMatrixMultiplication a block of them). An access aligned to
//! the scalar's size through a pointer to that scalar can only have been stepped by a multiple of the size, so the
//! step is rewritten here, in the text, as a step in elements: `ashr` by the size's logarithm, a typed
//! getelementptr, and the byte pointer as a cast of that for whatever else uses it (a store of the pointer into a
//! local table, in those kernels).
//!
//! Deliberately narrow: typed pointers only (what Apple's libraries are compiled to); the byte pointer must come from
//! a cast of a pointer to float, half, double, i16, i32 or i64; every cast of the stepped pointer back must be to that
//! same type, and at least one load or store through such a cast must be aligned to the type's size.

use crate::fxhash::HashMap;
use std::borrow::Cow;

/// The scalar types this is done for, with the logarithm of their size in bytes.
fn scalar_shift(ty: &str) -> Option<u32> {
    match ty {
        "half" | "i16" => Some(1),
        "float" | "i32" => Some(2),
        "double" | "i64" => Some(3),
        _ => None,
    }
}

fn is_plain_local(name: &str) -> bool {
    name.len() > 1
        && name.starts_with('%')
        && name[1..].chars().all(|c| c.is_ascii_alphanumeric() || matches!(c, '.' | '_' | '-' | '$'))
}

/// `T addrspace(N)* %name` -> (T, N, name)
fn typed_pointer_operand(text: &str) -> Option<(&str, &str, &str)> {
    let mut words = text.split_whitespace();
    let (ty, space, name) = (words.next()?, words.next()?, words.next()?);
    if words.next().is_some() || !is_plain_local(name) {
        return None;
    }
    let space = space.strip_prefix("addrspace(")?.strip_suffix(")*")?;
    Some((ty, space, name))
}

struct ByteStep {
    line: usize,
    from: String,
    index_ty: String,
    offset: String,
}

/// One function's lines rewritten in place; how many byte steps were turned into steps in elements.
fn lower_function(body: &mut [String]) -> usize {
    // %b = bitcast T addrspace(N)* %p to i8 addrspace(N)*          -> b: (p, T, N)
    let mut byte_views: HashMap<String, (String, String, String)> = HashMap::default();
    // %q = getelementptr [inbounds] i8, i8 addrspace(N)* %b, iW off
    let mut steps: Vec<(String, ByteStep)> = Vec::new();
    // %r = bitcast i8 addrspace(N)* %q to T addrspace(N)*          -> q: [(line, r, T)]
    let mut views_back: HashMap<String, Vec<(usize, String, String)>> = HashMap::default();
    // the smallest alignment a pointer is loaded or stored through with
    let mut aligned: HashMap<String, u64> = HashMap::default();

    for (index, line) in body.iter().enumerate() {
        let line = line.trim();
        if let Some(rest) = line.strip_prefix("store ") {
            // store T %v, T addrspace(N)* %r, align A
            let mut parts = rest.split(", ");
            let (Some(_value), Some(pointer), Some(align)) = (parts.next(), parts.next(), parts.next()) else {
                continue;
            };
            if let (Some((_, _, name)), Some(align)) = (
                typed_pointer_operand(pointer),
                align.strip_prefix("align ").and_then(|a| a.trim().parse::<u64>().ok()),
            ) {
                let entry = aligned.entry(name.to_string()).or_insert(align);
                *entry = (*entry).min(align);
            }
            continue;
        }
        let Some((result, rest)) = line.split_once(" = ") else { continue };
        if !is_plain_local(result) {
            continue;
        }
        if let Some(rest) = rest.strip_prefix("load ") {
            // load T, T addrspace(N)* %r, align A
            let mut parts = rest.split(", ");
            let (Some(_ty), Some(pointer), Some(align)) = (parts.next(), parts.next(), parts.next()) else {
                continue;
            };
            if let (Some((_, _, name)), Some(align)) = (
                typed_pointer_operand(pointer),
                align.strip_prefix("align ").and_then(|a| a.trim().parse::<u64>().ok()),
            ) {
                let entry = aligned.entry(name.to_string()).or_insert(align);
                *entry = (*entry).min(align);
            }
        } else if let Some(rest) = rest.strip_prefix("bitcast ") {
            let Some((from, to)) = rest.split_once(" to ") else { continue };
            let Some((from_ty, from_space, from_name)) = typed_pointer_operand(from) else { continue };
            let mut to_words = to.split_whitespace();
            let (Some(to_ty), Some(to_space), None) = (to_words.next(), to_words.next(), to_words.next()) else {
                continue;
            };
            if to_space.strip_prefix("addrspace(").and_then(|s| s.strip_suffix(")*")) != Some(from_space) {
                continue;
            }
            if to_ty == "i8" && scalar_shift(from_ty).is_some() {
                byte_views.insert(
                    result.to_string(),
                    (from_name.to_string(), from_ty.to_string(), from_space.to_string()),
                );
            } else if from_ty == "i8" && scalar_shift(to_ty).is_some() {
                views_back
                    .entry(from_name.to_string())
                    .or_default()
                    .push((index, result.to_string(), to_ty.to_string()));
            }
        } else if let Some(rest) = rest.strip_prefix("getelementptr ") {
            let rest = rest.strip_prefix("inbounds ").unwrap_or(rest);
            let Some(rest) = rest.strip_prefix("i8, ") else { continue };
            let mut parts = rest.split(", ");
            let (Some(base), Some(step), None) = (parts.next(), parts.next(), parts.next()) else { continue };
            let Some(("i8", _, base)) = typed_pointer_operand(base) else { continue };
            let mut step_words = step.split_whitespace();
            let (Some(index_ty), Some(offset), None) = (step_words.next(), step_words.next(), step_words.next()) else {
                continue;
            };
            if !index_ty.starts_with('i') || !(is_plain_local(offset) || offset.parse::<i64>().is_ok()) {
                continue;
            }
            steps.push((
                result.to_string(),
                ByteStep {
                    line: index,
                    from: base.to_string(),
                    index_ty: index_ty.to_string(),
                    offset: offset.to_string(),
                },
            ));
        }
    }

    let mut lowered = 0;
    for (stepped, step) in steps {
        let Some((pointer, ty, space)) = byte_views.get(&step.from) else { continue };
        let Some(shift) = scalar_shift(ty) else { continue };
        let Some(back) = views_back.get(&stepped) else { continue };
        if back.iter().any(|(_, _, back_ty)| back_ty != ty) {
            continue;
        }
        if !back.iter().any(|(_, name, _)| aligned.get(name).is_some_and(|align| *align >= 1 << shift)) {
            continue;
        }
        let name = format!("%arcxe.bs.{}", &stepped[1..]);
        let mut lines = Vec::new();
        let elements = match step.offset.parse::<i64>() {
            Ok(bytes) if bytes % (1 << shift) != 0 => continue,
            Ok(bytes) => (bytes >> shift).to_string(),
            Err(_) => {
                lines.push(format!("  {name}.s = ashr {} {}, {shift}", step.index_ty, step.offset));
                format!("{name}.s")
            }
        };
        lines.push(format!(
            "  {name}.t = getelementptr inbounds {ty}, {ty} addrspace({space})* {pointer}, {} {elements}",
            step.index_ty
        ));
        lines.push(format!("  {stepped} = bitcast {ty} addrspace({space})* {name}.t to i8 addrspace({space})*"));
        body[step.line] = lines.join("\n");
        for (line, result, _) in back {
            body[*line] = format!("  {result} = bitcast {ty} addrspace({space})* {name}.t to {ty} addrspace({space})*");
        }
        lowered += 1;
    }
    lowered
}

pub(super) fn lower_scalar_pointer_byte_steps(san_ll: &str) -> Cow<'_, str> {
    if !san_ll.contains("getelementptr") || !san_ll.contains("i8, i8 addrspace(") {
        return Cow::Borrowed(san_ll);
    }
    let mut lines: Vec<String> = san_ll.lines().map(str::to_string).collect();
    let mut lowered = 0;
    let mut at = 0;
    while at < lines.len() {
        if !lines[at].starts_with("define ") {
            at += 1;
            continue;
        }
        let end = (at..lines.len()).find(|&i| lines[i] == "}").unwrap_or(lines.len() - 1);
        lowered += lower_function(&mut lines[at..=end]);
        at = end + 1;
    }
    if lowered == 0 {
        return Cow::Borrowed(san_ll);
    }
    let mut out = lines.join("\n");
    if san_ll.ends_with('\n') {
        out.push('\n');
    }
    Cow::Owned(out)
}

#[cfg(test)]
mod tests {
    use super::lower_scalar_pointer_byte_steps;

    const STEPPED: &str = "define void @k(float addrspace(1)* %0, i64 %1, i64 %2) {\n  \
        %4 = getelementptr inbounds float, float addrspace(1)* %0, i64 %1\n  \
        %5 = bitcast float addrspace(1)* %4 to i8 addrspace(1)*\n  \
        %6 = getelementptr inbounds i8, i8 addrspace(1)* %5, i64 %2\n  \
        %7 = bitcast i8 addrspace(1)* %6 to float addrspace(1)*\n  \
        %8 = load float, float addrspace(1)* %7, align 4, !tbaa !1\n  \
        store float %8, float addrspace(1)* %0, align 4\n  \
        ret void\n}\n";

    /// A kernel that reads `in[gid.x]` stepped on by `gid.y * 20` bytes, as the matrix kernels of Metal Performance
    /// Shaders read a row (written for this test).
    const KERNEL: &str = r#"target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"

define void @row_kernel(float addrspace(1)* nocapture noundef writeonly "air-buffer-no-alias" %0, float addrspace(1)* nocapture noundef readonly "air-buffer-no-alias" %1, <2 x i32> noundef %2) local_unnamed_addr {
  %4 = extractelement <2 x i32> %2, i64 0
  %5 = extractelement <2 x i32> %2, i64 1
  %6 = zext i32 %4 to i64
  %7 = getelementptr inbounds float, float addrspace(1)* %1, i64 %6
  %8 = bitcast float addrspace(1)* %7 to i8 addrspace(1)*
  %9 = mul i32 %5, 20
  %10 = zext i32 %9 to i64
  %11 = getelementptr inbounds i8, i8 addrspace(1)* %8, i64 %10
  %12 = bitcast i8 addrspace(1)* %11 to float addrspace(1)*
  %13 = load float, float addrspace(1)* %12, align 4
  %14 = getelementptr inbounds float, float addrspace(1)* %0, i64 %6
  store float %13, float addrspace(1)* %14, align 4
  ret void
}

!llvm.module.flags = !{!0, !1, !2, !3, !4, !5}
!air.version = !{!6}
!air.language_version = !{!7}
!air.kernel = !{!8}

!0 = !{i32 7, !"air.max_device_buffers", i32 31}
!1 = !{i32 7, !"air.max_constant_buffers", i32 31}
!2 = !{i32 7, !"air.max_threadgroup_buffers", i32 31}
!3 = !{i32 7, !"air.max_textures", i32 128}
!4 = !{i32 7, !"air.max_read_write_textures", i32 8}
!5 = !{i32 7, !"air.max_samplers", i32 16}
!6 = !{i32 2, i32 8, i32 0}
!7 = !{!"Metal", i32 4, i32 0, i32 0}
!8 = !{void (float addrspace(1)*, float addrspace(1)*, <2 x i32>)* @row_kernel, !9, !10}
!9 = !{}
!10 = !{!11, !12, !13}
!11 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!12 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"in"}
!13 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
"#;

    #[test]
    fn a_kernel_that_steps_a_float_pointer_by_bytes_reads_one_float_where_the_step_leads() {
        let spv = crate::translate_native_no_retry_constructed_with_options(
            KERNEL,
            crate::passes::Stage::Kernel,
            crate::passes::TransformOptions::default(),
        )
        .expect("the kernel translates");
        let text = crate::disassemble(&spv).unwrap_or_default();
        // the step is a number of floats (the bytes shifted right by two) ...
        assert!(text.contains("OpShiftRightArithmetic"), "{text}");
        // ... and the float is loaded whole, not put together from the low bytes of four floats
        assert!(!text.contains("OpUConvert %uchar"), "{text}");
    }

    #[test]
    fn a_byte_step_read_back_as_the_scalar_becomes_a_step_in_elements() {
        let out = lower_scalar_pointer_byte_steps(STEPPED);
        assert!(out.contains("%arcxe.bs.6.s = ashr i64 %2, 2"), "{out}");
        assert!(out.contains("%arcxe.bs.6.t = getelementptr inbounds float, float addrspace(1)* %4, i64 %arcxe.bs.6.s"), "{out}");
        assert!(out.contains("%6 = bitcast float addrspace(1)* %arcxe.bs.6.t to i8 addrspace(1)*"), "{out}");
        assert!(out.contains("%7 = bitcast float addrspace(1)* %arcxe.bs.6.t to float addrspace(1)*"), "{out}");
        assert!(!out.contains("getelementptr inbounds i8"), "{out}");
    }

    #[test]
    fn a_constant_step_is_divided_and_one_that_does_not_divide_is_left() {
        let whole = STEPPED.replace("i64 %2\n", "i64 12\n");
        let out = lower_scalar_pointer_byte_steps(&whole);
        assert!(out.contains("getelementptr inbounds float, float addrspace(1)* %4, i64 3"), "{out}");
        let odd = STEPPED.replace("i64 %2\n", "i64 6\n");
        assert_eq!(lower_scalar_pointer_byte_steps(&odd), odd);
    }

    #[test]
    fn what_is_not_that_shape_is_left_as_it_is() {
        // read as bytes; read as another type; read with less than the type's alignment
        let bytes = STEPPED
            .replace("%7 = bitcast i8 addrspace(1)* %6 to float addrspace(1)*\n  ", "")
            .replace("%8 = load float, float addrspace(1)* %7, align 4, !tbaa !1", "%7 = load i8, i8 addrspace(1)* %6, align 1\n  %8 = uitofp i8 %7 to float");
        assert_eq!(lower_scalar_pointer_byte_steps(&bytes), bytes);
        let other = STEPPED
            .replace("to float addrspace(1)*\n  %8", "to i32 addrspace(1)*\n  %8")
            .replace("%8 = load float, float addrspace(1)* %7, align 4, !tbaa !1", "%9 = load i32, i32 addrspace(1)* %7, align 4\n  %8 = uitofp i32 %9 to float");
        assert_eq!(lower_scalar_pointer_byte_steps(&other), other);
        let unaligned = STEPPED.replace("%7, align 4, !tbaa !1", "%7, align 1");
        assert_eq!(lower_scalar_pointer_byte_steps(&unaligned), unaligned);
    }
}
