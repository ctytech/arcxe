//! ArcXe (2026-11-29): a barrier in a function that is no kernel.
//!
//! Found by Khronos's WebGL 2 conformance tests in a browser (`conformance2/extensions/
//! webgl-shader-pixel-local-storage`): for a GPU without framebuffer fetch ANGLE keeps a pixel's local storage in
//! a texture that the fragment function reads and writes inside a raster order group, with
//! `simdgroup_barrier(mem_flags::mem_texture)` before and after the write:
//!
//! ```text
//! %11 = tail call { <4 x float>, i8 } @air.read_texture_2d.v4f32(... %ANGLE_images.0, ...)
//! tail call void @air.simdgroup.barrier(i32 4, i32 4)
//! tail call void @air.write_texture_2d.v4f32(... %ANGLE_images.0, ...)
//! tail call void @air.simdgroup.barrier(i32 4, i32 4)
//! ```
//!
//! The emitter makes `OpControlBarrier` of the call, which SPIR-V has for kernels (and tessellation control) only,
//! and the module's own check then refuses the function ("owned OpControlBarrier is reachable from an unsupported
//! execution model"): the pipeline state was not made and the page's pixels stayed as they were.
//!
//! A fragment or a vertex function has no threads to hold back for one another. What is left of the call there is
//! what it says of memory: the writes named by its flags are done before anything after it reads. That is
//! `air.atomic.fence`, which the emitter turns into `OpMemoryBarrier`, an instruction every stage may have. So in
//! a module whose entry point is a fragment or a vertex function the call is rewritten:
//!
//! ```text
//! tail call void @air.atomic.fence(i32 4, i32 0, i32 2)        ; the same flags, device scope
//! ```
//!
//! A kernel's barriers are left as they are, and so is a call whose flags are not a number written in the call.
use std::borrow::Cow;

const BARRIERS: [&str; 2] = ["@air.simdgroup.barrier(", "@air.wg.barrier("];
const FENCE_DECLARATION: &str = "declare void @air.atomic.fence(i32, i32, i32)";

/// The call's flags, if `line` is a call of one of the barriers with its first operand a literal:
/// (what stands before the callee, the flags, what stands behind the closing parenthesis).
fn barrier_call(line: &str) -> Option<(&str, &str, &str)> {
    let trimmed = line.trim_start();
    if !(trimmed.starts_with("call void @air.") || trimmed.starts_with("tail call void @air.")) {
        return None;
    }
    let (at, callee) = BARRIERS.iter().find_map(|callee| line.find(callee).map(|at| (at, *callee)))?;
    let operands_at = at + callee.len();
    let close = operands_at + line[operands_at..].find(')')?;
    let first = line[operands_at..close].split(',').next()?.trim();
    let flags = first.strip_prefix("i32 ")?.trim();
    if flags.is_empty() || !flags.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    Some((&line[..at], flags, &line[close + 1..]))
}

pub(super) fn lower_barriers_outside_kernels(san_ll: &str) -> Cow<'_, str> {
    if !BARRIERS.iter().any(|callee| san_ll.contains(callee)) {
        return Cow::Borrowed(san_ll);
    }
    let named = |name: &str| san_ll.lines().any(|line| line.starts_with(name));
    if named("!air.kernel") || !(named("!air.fragment") || named("!air.vertex")) {
        return Cow::Borrowed(san_ll);
    }
    let mut out: Vec<String> = Vec::new();
    let mut lowered = 0;
    let mut declared = san_ll.contains("declare void @air.atomic.fence(");
    for line in san_ll.lines() {
        if let Some((before, flags, after)) = barrier_call(line) {
            out.push(format!("{before}@air.atomic.fence(i32 {flags}, i32 0, i32 2){after}"));
            lowered += 1;
            continue;
        }
        out.push(line.to_string());
        // (the fence is declared where the barrier is: among the declarations, wherever the module has them)
        if !declared && line.starts_with("declare void @air.") && BARRIERS.iter().any(|callee| line.contains(callee)) {
            out.push(FENCE_DECLARATION.to_string());
            declared = true;
        }
    }
    if lowered == 0 {
        return Cow::Borrowed(san_ll);
    }
    if !declared {
        out.push(FENCE_DECLARATION.to_string());
    }
    let mut text = out.join("\n");
    if san_ll.ends_with('\n') {
        text.push('\n');
    }
    Cow::Owned(text)
}

#[cfg(test)]
mod tests {
    use super::lower_barriers_outside_kernels;
    use std::borrow::Cow;

    fn module(entry: &str, call: &str) -> String {
        format!(
            "define void @f() {{\nentry:\n  {call}\n  ret void\n}}\n\n\
declare void @air.simdgroup.barrier(i32, i32) local_unnamed_addr #1\n\n{entry} = !{{!0}}\n!0 = !{{void ()* @f, !1, !1}}\n!1 = !{{}}\n"
        )
    }

    #[test]
    fn a_fragment_functions_barrier_becomes_a_fence_with_its_flags() {
        let ll = module("!air.fragment", "tail call void @air.simdgroup.barrier(i32 4, i32 4) #9");
        let out = lower_barriers_outside_kernels(&ll).into_owned();
        assert!(out.contains("  tail call void @air.atomic.fence(i32 4, i32 0, i32 2) #9\n"), "{out}");
        assert!(!out.contains("call void @air.simdgroup.barrier("), "{out}");
        assert!(out.contains("\ndeclare void @air.atomic.fence(i32, i32, i32)\n"), "{out}");
        assert_eq!(out.matches("declare void @air.atomic.fence(").count(), 1, "{out}");
        // the form of a later language version: three operands, the flags first
        let three = module("!air.vertex", "call void @air.wg.barrier(i32 1, i32 5, i32 1)");
        let out = lower_barriers_outside_kernels(&three).into_owned();
        assert!(out.contains("  call void @air.atomic.fence(i32 1, i32 0, i32 2)\n"), "{out}");
    }

    #[test]
    fn a_kernels_barrier_and_a_barrier_with_flags_that_are_no_number_stay() {
        let kernel = module("!air.kernel", "tail call void @air.simdgroup.barrier(i32 4, i32 4) #9");
        assert!(matches!(lower_barriers_outside_kernels(&kernel), Cow::Borrowed(_)));
        let computed = module("!air.fragment", "tail call void @air.simdgroup.barrier(i32 %flags, i32 4) #9");
        assert!(matches!(lower_barriers_outside_kernels(&computed), Cow::Borrowed(_)));
        let none = module("!air.fragment", "ret void");
        assert!(matches!(lower_barriers_outside_kernels(&none), Cow::Borrowed(_)));
        // a module that says of no function what it is: not known to be anything but a kernel
        let unnamed = module("!air.other", "tail call void @air.simdgroup.barrier(i32 4, i32 4) #9");
        assert!(matches!(lower_barriers_outside_kernels(&unnamed), Cow::Borrowed(_)));
    }
}
