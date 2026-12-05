// ArcXe (2026-12-05): two things a card of GPU family Metal3 has, which this project's driver brought with that
// family (metal/driver/AXMAccel.m, AXMFunctions.m; tools/metal/amt_metal3.m has the same on the card), and which
// Metal source compiled by Apple's compiler did not get through the translator:
//
//   - an intersection query into a primitive acceleration structure was started with a mask of 0 and met nothing;
//   - a function table filled at run time was refused unless the module had opaque pointers, which Apple's
//     compiler does not write for Metal source.
//
// The test data is this project's own: the functions k_query, k_table, op_add and op_mul, written for these tests
// and compiled by Apple's compiler (src/testdata/arcxe_query_primitive.ll, arcxe_table_*.ll).
use metal2vulkan::passes::Stage;
use metal2vulkan::{disassemble, specialize_runtime_table_module, translate_sanitized_native};
use std::path::PathBuf;

fn tmp(name: &str) -> PathBuf {
    let d = std::env::temp_dir().join(format!("m2v_arcxe_metal3_{name}_{}", std::process::id()));
    let _ = std::fs::create_dir_all(&d);
    d
}

const QUERY: &str = include_str!("../src/testdata/arcxe_query_primitive.ll");
const TABLE: &str = include_str!("../src/testdata/arcxe_table_kernel.ll");
const ADD: &str = include_str!("../src/testdata/arcxe_table_add.ll");
const MUL: &str = include_str!("../src/testdata/arcxe_table_mul.ll");

#[test]
fn a_query_into_a_primitive_structure_lets_every_instance_mask_through() {
    assert!(
        QUERY.contains("@air.reset_intersection_query.triangle_data("),
        "the test data starts a query into a primitive structure"
    );
    let spv = translate_sanitized_native(QUERY, Stage::Kernel, &tmp("query")).expect("translate");
    let asm = disassemble(&spv).expect("disassemble");
    let init = asm
        .lines()
        .find(|l| l.contains("OpRayQueryInitializeKHR"))
        .unwrap_or_else(|| panic!("no ray query is started in\n{asm}"));
    // OpRayQueryInitializeKHR <query> <structure> <flags> <mask> ...
    let words: Vec<&str> = init.split_whitespace().collect();
    let at = words.iter().position(|w| *w == "OpRayQueryInitializeKHR").unwrap();
    let mask = words[at + 4];
    let definition = asm
        .lines()
        .find(|l| l.trim_start().starts_with(&format!("{mask} = OpConstant ")))
        .unwrap_or_else(|| panic!("the mask {mask} is no constant in\n{asm}"));
    assert!(
        definition.trim_end().ends_with(" 255"),
        "the query's mask is 255, not {definition}\n{asm}"
    );
}

#[test]
fn a_function_table_that_is_a_typed_pointer_is_read_as_its_entries() {
    assert!(
        TABLE.contains("@air.get_function_pointer_visible_function_table(%struct._visible_function_table_t addrspace(1)*"),
        "the test data looks a function up in a table that is a typed pointer"
    );
    let candidates = [("op_add".to_string(), ADD.to_string()), ("op_mul".to_string(), MUL.to_string())];
    let linked = specialize_runtime_table_module(TABLE, Stage::Kernel, Vec::new(), &candidates).expect("the table links");
    assert!(
        linked.contains("bitcast %struct._visible_function_table_t addrspace(1)* %table.coerce to i64 addrspace(1)*"),
        "the table is read as numbers of 64 bits:\n{linked}"
    );
    let spv = translate_sanitized_native(&linked, Stage::Kernel, &tmp("table")).expect("translate");
    let asm = disassemble(&spv).expect("disassemble");
    // a lookup is a choice among the two candidates by the entry's number: 1 the first, 2 the second
    assert!(asm.contains("OpSwitch"), "{asm}");
    assert!(asm.contains("OpFAdd") && asm.contains("OpFMul"), "both candidates are in the module:\n{asm}");
}
