// ArcXe (2026-12-05): a sample's min_lod_clamp(), the least level of detail a function lets a sample read. The
// translator carried it for a sample with gradients and left it out of every other without a word, so a function
// read levels it had asked not to (found when this project went through what Metal's base class answers for a
// device of GPU family Mac2: "Shader Min LOD Clamp"; docs/HOW-IT-WORKS.md, section 9). It is carried now: as
// SPIR-V's MinLod operand where the card computes the level, and as the greater of the two where the level is
// given, which is every sample outside a fragment function.
//
// The test data is this project's own: four functions written for these tests and compiled by Apple's compiler
// (src/testdata/arcxe_min_lod.metal, arcxe_min_lod_*.ll). tools/metal/amt_texture.m has the same on the card
// (texture.mip_min_lod), but for the vertex function, which Apple's own compiler makes no pipeline state of.
use metal2vulkan::passes::Stage;
use metal2vulkan::{disassemble, translate_sanitized_native};
use std::path::PathBuf;

fn tmp(name: &str) -> PathBuf {
    let d = std::env::temp_dir().join(format!("m2v_arcxe_min_lod_{name}_{}", std::process::id()));
    let _ = std::fs::create_dir_all(&d);
    d
}

const PLAIN: &str = include_str!("../src/testdata/arcxe_min_lod_plain.ll");
const BIAS_OFFSET: &str = include_str!("../src/testdata/arcxe_min_lod_bias_offset.ll");
const COMPARE: &str = include_str!("../src/testdata/arcxe_min_lod_compare.ll");
const VERTEX: &str = include_str!("../src/testdata/arcxe_min_lod_vertex.ll");

fn translated(text: &str, stage: Stage, name: &str) -> String {
    let spv = translate_sanitized_native(text, stage, &tmp(name)).expect("translate");
    disassemble(&spv).expect("disassemble")
}

/// The one instruction of the module whose opcode starts with `OpImageSample`, in words.
fn sample<'a>(asm: &'a str) -> Vec<&'a str> {
    let mut lines = asm.lines().filter(|l| l.contains(" OpImageSample"));
    let line = lines.next().unwrap_or_else(|| panic!("no sample in\n{asm}"));
    assert!(lines.next().is_none(), "one sample:\n{asm}");
    line.split_whitespace().collect()
}

/// The words of the instruction that defines `id`, its opcode first.
fn definition<'a>(asm: &'a str, id: &str) -> Vec<&'a str> {
    let head = format!("{id} = ");
    let line = asm
        .lines()
        .find(|l| l.trim_start().starts_with(&head))
        .unwrap_or_else(|| panic!("{id} is not defined in\n{asm}"));
    line.trim_start()[head.len()..].split_whitespace().collect()
}

/// Is `id` the 32-bit float constant 2.0?
fn is_two(asm: &str, id: &str) -> bool {
    let def = definition(asm, id);
    def[0] == "OpConstant" && matches!(def[2], "2" | "2.0" | "1073741824")
}

fn declares_min_lod(asm: &str) -> bool {
    asm.lines().any(|l| l.split_whitespace().eq(["OpCapability", "MinLod"]))
}

#[test]
fn a_fragment_sample_carries_its_least_level_as_the_min_lod_operand() {
    assert!(
        PLAIN.contains("i1 false, float 0.000000e+00, float %0, i32 0)"),
        "the test data samples with a clamp that is read from a buffer, and no bias"
    );
    let asm = translated(PLAIN, Stage::Fragment, "plain");
    let s = sample(&asm);
    // <id> = OpImageSampleImplicitLod <type> <sampled image> <coordinate> MinLod <clamp>
    assert_eq!(s[2], "OpImageSampleImplicitLod", "{s:?}\n{asm}");
    assert_eq!(s[6], "MinLod", "{s:?}\n{asm}");
    assert_eq!(s.len(), 8, "{s:?}\n{asm}");
    assert_eq!(definition(&asm, s[7])[0], "OpLoad", "the clamp is the value read from the buffer\n{asm}");
    assert!(declares_min_lod(&asm), "the module says it uses MinLod:\n{asm}");
}

#[test]
fn a_bias_and_an_offset_stand_before_the_least_level() {
    assert!(
        BIAS_OFFSET.contains("<2 x i32> <i32 1, i32 0>, i1 false, float 5.000000e-01, float 2.000000e+00, i32 0)"),
        "the test data samples with an offset, a bias of 0.5 and a clamp of 2"
    );
    let asm = translated(BIAS_OFFSET, Stage::Fragment, "bias_offset");
    let s = sample(&asm);
    // <id> = OpImageSampleImplicitLod <type> <sampled image> <coordinate> Bias|ConstOffset|MinLod <bias> <offset> <clamp>
    assert_eq!(s[2], "OpImageSampleImplicitLod", "{s:?}\n{asm}");
    assert_eq!(s[6], "Bias|ConstOffset|MinLod", "{s:?}\n{asm}");
    assert_eq!(s.len(), 10, "{s:?}\n{asm}");
    assert!(is_two(&asm, s[9]), "the last operand is the clamp, 2: {s:?}\n{asm}");
    assert!(declares_min_lod(&asm), "{asm}");
}

#[test]
fn a_comparison_carries_its_least_level() {
    assert!(
        COMPARE.contains("@air.sample_compare_depth_2d.f32(") && COMPARE.contains("float 0.000000e+00, float 2.000000e+00, i32 0)"),
        "the test data compares a depth texture's sample, with a clamp of 2"
    );
    let asm = translated(COMPARE, Stage::Fragment, "compare");
    let s = sample(&asm);
    // <id> = OpImageSampleDrefImplicitLod <type> <sampled image> <coordinate> <reference> MinLod <clamp>
    assert_eq!(s[2], "OpImageSampleDrefImplicitLod", "{s:?}\n{asm}");
    assert_eq!(s[7], "MinLod", "{s:?}\n{asm}");
    assert!(is_two(&asm, s[8]), "{s:?}\n{asm}");
    assert!(declares_min_lod(&asm), "{asm}");
}

#[test]
fn a_sample_without_derivatives_reads_the_greater_of_its_level_and_the_least() {
    assert!(
        VERTEX.contains("i1 false, float 0.000000e+00, float 2.000000e+00, i32 0)"),
        "the test data's vertex function samples with a clamp of 2"
    );
    let asm = translated(VERTEX, Stage::Vertex, "vertex");
    let s = sample(&asm);
    // <id> = OpImageSampleExplicitLod <type> <sampled image> <coordinate> Lod <level>: the operand MinLod may not
    // stand beside a level, so the level itself is lifted
    assert_eq!(s[2], "OpImageSampleExplicitLod", "{s:?}\n{asm}");
    assert_eq!(s[6], "Lod", "{s:?}\n{asm}");
    assert_eq!(s.len(), 8, "{s:?}\n{asm}");
    // <level> = OpSelect <float> <level below the clamp> <clamp> <level>
    let level = definition(&asm, s[7]);
    assert_eq!(level[0], "OpSelect", "{level:?}\n{asm}");
    assert!(is_two(&asm, level[3]), "the clamp where the level is below it: {level:?}\n{asm}");
    let below = definition(&asm, level[2]);
    assert_eq!(below[0], "OpFOrdLessThan", "{below:?}\n{asm}");
    assert_eq!((below[2], below[3]), (level[4], level[3]), "the level against the clamp: {below:?}\n{asm}");
    assert!(!declares_min_lod(&asm), "no MinLod operand, and none declared:\n{asm}");
}
