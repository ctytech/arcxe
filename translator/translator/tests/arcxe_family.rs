// ArcXe (2026-11-29): two things a card of GPU family Mac2 has, which this project's driver claims since a
// browser's GPU process asks the family first (metal/driver/AXMDevice.m; tools/metal/amt_family.m has the same two
// on the card).
//
// One test, because the second half sets a variable of the process's environment that every translation reads:
// in a file of its own it is a process of its own, and nothing else is translated beside it.
use metal2vulkan::passes::Stage;
use metal2vulkan::{disassemble, translate_sanitized_native};
use std::path::PathBuf;

fn tmp() -> PathBuf {
    let d = std::env::temp_dir().join(format!("m2v_arcxe_family_{}", std::process::id()));
    let _ = std::fs::create_dir_all(&d);
    d
}

fn asm(ll: &str) -> String {
    let spv = translate_sanitized_native(ll, Stage::Fragment, &tmp()).expect("translate");
    disassemble(&spv).expect("disassemble")
}

fn line_of(asm: &str, needle: &str) -> Option<usize> {
    asm.lines().position(|line| line.contains(needle))
}

const RASTER_ORDER: &str = include_str!("../src/testdata/arcxe_raster_order_group.ll");
const STENCIL_EXPORT: &str = include_str!("../src/testdata/arcxe_stencil_export.ll");
const FRAGMENT_BARRIER: &str = include_str!("../src/testdata/arcxe_fragment_barrier.ll");

#[test]
fn raster_order_groups_on_arguments_and_the_stencil_export_kept() {
    // --- a texture argument in a raster order group: the function runs inside the pixel interlock
    assert!(
        RASTER_ORDER.contains(r#"!"air.raster_order_group", i32 0"#),
        "the test data names the group"
    );
    let ordered = asm(RASTER_ORDER);
    assert!(line_of(&ordered, "OpCapability FragmentShaderPixelInterlockEXT").is_some(), "{ordered}");
    assert!(line_of(&ordered, "SPV_EXT_fragment_shader_interlock").is_some(), "{ordered}");
    assert!(line_of(&ordered, "PixelInterlockOrderedEXT").is_some(), "{ordered}");
    let begin = line_of(&ordered, "OpBeginInvocationInterlockEXT").expect("the interlock begins");
    let end = line_of(&ordered, "OpEndInvocationInterlockEXT").expect("the interlock ends");
    let read = line_of(&ordered, "OpImageRead").expect("the texture is read");
    let write = line_of(&ordered, "OpImageWrite").expect("the texture is written");
    let ret = line_of(&ordered, "OpReturn").expect("the function returns");
    assert!(
        begin < read && read < write && write < end && end < ret,
        "the read and the write lie between the interlock's begin and its end, and the end before the return:\n{ordered}"
    );
    assert_eq!(ordered.matches("OpBeginInvocationInterlockEXT").count(), 1, "{ordered}");
    assert_eq!(ordered.matches("OpEndInvocationInterlockEXT").count(), 1, "{ordered}");

    // ... and the same function without the group: no interlock, and the module asks no device for one
    let plain_ll = RASTER_ORDER.replace(r#"!"air.raster_order_group", i32 0, "#, "");
    assert_ne!(plain_ll, RASTER_ORDER, "the group was taken out of the metadata");
    let plain = asm(&plain_ll);
    assert!(line_of(&plain, "Interlock").is_none(), "{plain}");
    assert!(line_of(&plain, "OpImageWrite").is_some(), "{plain}");

    // --- the same function with a barrier before and after its write, as ANGLE writes WebGL's pixel local storage
    // (native/stage_barrier.rs): no kernel's barrier, which SPIR-V would not have in a fragment function, but a
    // memory barrier, and each where the call stood
    assert!(FRAGMENT_BARRIER.contains("call void @air.simdgroup.barrier("), "the test data has the barriers");
    let fenced = asm(FRAGMENT_BARRIER);
    assert!(line_of(&fenced, "OpControlBarrier").is_none(), "{fenced}");
    let barriers: Vec<usize> =
        fenced.lines().enumerate().filter(|(_, line)| line.contains("OpMemoryBarrier")).map(|(i, _)| i).collect();
    assert_eq!(barriers.len(), 2, "{fenced}");
    let begin = line_of(&fenced, "OpBeginInvocationInterlockEXT").expect("the interlock begins");
    let end = line_of(&fenced, "OpEndInvocationInterlockEXT").expect("the interlock ends");
    let read = line_of(&fenced, "OpImageRead").expect("the texture is read");
    let write = line_of(&fenced, "OpImageWrite").expect("the texture is written");
    assert!(
        begin < read && read < barriers[0] && barriers[0] < write && write < barriers[1] && barriers[1] < end,
        "read, barrier, write, barrier, all inside the interlock:\n{fenced}"
    );

    // --- a fragment function that gives the stencil reference. By itself the translator rewrites it for hardware
    // that cannot export one: a push constant names a bit, and the function discards by it.
    std::env::remove_var("NVMTL_STENCIL_EXPORT_NATIVE");
    let lowered = asm(STENCIL_EXPORT);
    assert!(line_of(&lowered, "PushConstant").is_some(), "{lowered}");
    assert!(line_of(&lowered, "FragStencilRefEXT").is_none(), "{lowered}");
    assert!(line_of(&lowered, "StencilExportEXT").is_none(), "{lowered}");

    // A driver whose Vulkan driver exports stencil says so, and the function keeps its output.
    std::env::set_var("NVMTL_STENCIL_EXPORT_NATIVE", "1");
    let native = asm(STENCIL_EXPORT);
    assert!(line_of(&native, "OpCapability StencilExportEXT").is_some(), "{native}");
    assert!(line_of(&native, "SPV_EXT_shader_stencil_export").is_some(), "{native}");
    assert!(line_of(&native, "StencilRefReplacingEXT").is_some(), "{native}");
    assert!(line_of(&native, "BuiltIn FragStencilRefEXT").is_some(), "{native}");
    assert!(line_of(&native, "PushConstant").is_none(), "no push constant, no discard by a bit:\n{native}");
    assert!(line_of(&native, "OpKill").is_none() && line_of(&native, "OpTerminateInvocation").is_none(), "{native}");

    // only "1" says so
    std::env::set_var("NVMTL_STENCIL_EXPORT_NATIVE", "0");
    assert!(line_of(&asm(STENCIL_EXPORT), "PushConstant").is_some());
    std::env::remove_var("NVMTL_STENCIL_EXPORT_NATIVE");
}
