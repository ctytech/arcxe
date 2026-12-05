// ArcXe (2026-12-05): what Core Animation's renderer asks of the translator on a device that says GPU family Mac2
// and whose vendor is Intel. It then draws with functions that hold a layer's values as halves, and those read a
// colour matrix through the address of a union whose first member begins with a float4: a half4 loaded from the
// first eight bytes of that float4. The translator refused the load ("cannot reinterpret load ... with
// non-bitcastable pointee"), Core Animation ends the process when a pipeline state is refused, and so the desktop's
// compositor was told a lower family until this was read (metal/driver/AXMDevice.m, axm_family_claim).
//
// The test data is this project's own: the function f_union_rows, written for this test and compiled by Apple's
// compiler (src/testdata/arcxe_union_rows.metal, arcxe_union_rows.ll).
use metal2vulkan::passes::Stage;
use metal2vulkan::{disassemble, translate_sanitized_native};
use std::path::PathBuf;

fn tmp(name: &str) -> PathBuf {
    let d = std::env::temp_dir().join(format!("m2v_arcxe_compositor_{name}_{}", std::process::id()));
    let _ = std::fs::create_dir_all(&d);
    d
}

const UNION_ROWS: &str = include_str!("../src/testdata/arcxe_union_rows.ll");

/// The operands of the instruction that defines `id`, with its opcode first.
fn definition<'a>(asm: &'a str, id: &str) -> Vec<&'a str> {
    let head = format!("{id} = ");
    let line = asm
        .lines()
        .find(|l| l.trim_start().starts_with(&head))
        .unwrap_or_else(|| panic!("{id} is not defined in\n{asm}"));
    line.trim_start()[head.len()..].split_whitespace().collect()
}

#[test]
fn a_half4_is_read_from_the_first_bytes_of_a_union_that_begins_with_a_float4() {
    assert!(
        UNION_ROWS.contains("%union.anon = type { %struct.anon }")
            && UNION_ROWS.contains("%struct.anon = type { <4 x float>, <4 x half>, [8 x i8] }")
            && UNION_ROWS.contains("bitcast %union.anon addrspace(2)* %0 to <4 x half> addrspace(2)*"),
        "the test data loads a half4 through the address of a union whose first member begins with a float4"
    );
    let spv = translate_sanitized_native(UNION_ROWS, Stage::Fragment, &tmp("union_rows")).expect("translate");
    let asm = disassemble(&spv).expect("disassemble");

    // The first row: the float4's two leading lanes, and their 64 bits read as four halves. A cast between vectors
    // keeps the order of memory (lower lanes in the lower bits), so the row's x and y are the bits of the float4's
    // x, and z and w those of its y.
    let cast = asm
        .lines()
        .filter(|l| l.contains("OpBitcast"))
        .map(|l| l.trim_start().split_whitespace().collect::<Vec<_>>())
        .find(|w| {
            // <id> = OpBitcast <type> <value>
            let value = definition(&asm, w[4]);
            value[0] == "OpVectorShuffle" && value[value.len() - 2..] == ["0", "1"]
        })
        .unwrap_or_else(|| panic!("no cast of a vector's two leading lanes in\n{asm}"));
    let lanes = definition(&asm, cast[4]);
    // OpVectorShuffle <type> <a> <b> 0 1: both operands the one loaded float4
    assert_eq!(lanes.len(), 6, "two lanes are taken: {lanes:?}\n{asm}");
    assert_eq!(lanes[2], lanes[3], "from one vector: {lanes:?}\n{asm}");
    let loaded = definition(&asm, lanes[2]);
    assert_eq!(loaded[0], "OpLoad", "which is loaded from the buffer: {loaded:?}\n{asm}");
    let float4 = definition(&asm, loaded[1]);
    let half4 = definition(&asm, cast[3]);
    let scalar = |v: &[&str]| definition(&asm, v[1]).join(" ");
    assert_eq!((float4[0], float4[2]), ("OpTypeVector", "4"), "a vector of four: {float4:?}\n{asm}");
    assert_eq!(scalar(&float4), "OpTypeFloat 32", "floats\n{asm}");
    assert_eq!((half4[0], half4[2]), ("OpTypeVector", "4"), "read as a vector of four: {half4:?}\n{asm}");
    assert_eq!(scalar(&half4), "OpTypeFloat 16", "halves\n{asm}");
    let two = definition(&asm, lanes[1]);
    assert_eq!((two[0], two[2]), ("OpTypeVector", "2"), "through two of the floats: {two:?}\n{asm}");
}
