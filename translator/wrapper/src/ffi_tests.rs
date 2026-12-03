//! ArcXe (2026-12-03): new tests of the C interface (lib.rs) that call its exported functions as a C caller does, with
//! raw pointers, lengths and an error buffer. The tests of that kind already in lib.rs stay there, under their names.

use super::*;
use std::ffi::{CStr, CString};
use std::os::raw::c_char;

// ArcXe (2026-12-03): a panic that reaches an extern "C" function ends the whole process (Rust 1.81 and later), this
// test binary included. So each case that makes the translator panic runs alone in a child process of the test
// binary: the test fails if the child does not pass, and the child passes only if the export returned -1 with
// "translator panicked: " and the expected panic's message in its error buffer.
const CHILD: &str = "NVMTL_FFI_TESTS_CHILD";

/// In the test: runs `test` (its full name) alone in a child process, checks that it passed, and returns false.
/// In the child: returns true, and the caller runs the case.
fn in_child(test: &str) -> bool {
    if std::env::var_os(CHILD).is_some() {
        return true;
    }
    let exe = std::env::current_exe().expect("the test binary's path");
    let out = std::process::Command::new(exe)
        .args(["--exact", test, "--test-threads=1"])
        .env(CHILD, "1")
        .output()
        .expect("a child process of the test binary");
    let passed = String::from_utf8_lossy(&out.stdout).contains("test result: ok. 1 passed");
    assert!(out.status.success() && passed, "{test} in a child process: {}\n{}", out.status,
            String::from_utf8_lossy(&out.stderr));
    false
}

fn refused_as_a_panic(rc: i32, err: &[c_char], panic: &str) {
    let msg = unsafe { CStr::from_ptr(err.as_ptr()) }.to_string_lossy();
    assert_eq!(rc, -1, "the export returned {rc}: {msg}");
    assert!(msg.starts_with("translator panicked: ") && msg.contains(panic), "error buffer: {msg:?}");
}

const KERNEL: &str = r#"
target triple = "spirv-unknown-vulkan1.2"

define void @k(ptr addrspace(1) %out) {
entry:
  store i32 1, ptr addrspace(1) %out, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @k, !1, !2}
!1 = !{}
!2 = !{!3}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
"#;

// Holding the threadgroup lengths' RefCell makes the translation's own borrow of it (apply_tg) panic: it stands for
// any panic inside the translator.
#[test]
fn translate_returns_an_error_when_the_translator_panics() {
    if !in_child("ffi_tests::translate_returns_an_error_when_the_translator_panics") {
        return;
    }
    let (ll, stage) = (CString::new(KERNEL).unwrap(), CString::new("kernel").unwrap());
    let (mut out, mut out_len) = (std::ptr::null_mut(), 0usize);
    let mut err = [0 as c_char; 512];
    let rc = TG_LEN.with(|lengths| {
        let _held = lengths.borrow_mut();
        nvmtl_translate(ll.as_ptr(), stage.as_ptr(), &mut out, &mut out_len, err.as_mut_ptr(), err.len())
    });
    refused_as_a_panic(rc, &err, "already mutably borrowed");
}

// The same through the sampler path, which reaches apply_tg as well.
#[test]
fn translate_samplers_returns_an_error_when_the_translator_panics() {
    if !in_child("ffi_tests::translate_samplers_returns_an_error_when_the_translator_panics") {
        return;
    }
    let (ll, stage) = (CString::new(KERNEL).unwrap(), CString::new("kernel").unwrap());
    let json = CString::new(r#"{"constants":{},"samplers":{}}"#).unwrap();
    let (mut out, mut out_len) = (std::ptr::null_mut(), 0usize);
    let mut err = [0 as c_char; 512];
    let rc = TG_LEN.with(|lengths| {
        let _held = lengths.borrow_mut();
        unsafe {
            nvmtl_translate_samplers(ll.as_ptr(), stage.as_ptr(), json.as_ptr(), &mut out, &mut out_len,
                                     err.as_mut_ptr(), err.len())
        }
    });
    refused_as_a_panic(rc, &err, "already mutably borrowed");
}

// A vector of 4294967295 lanes makes the reflection's bit width (32 bits times the lanes, a u32) overflow. That
// panics only where overflow is checked, as in this test build; a release build wraps.
#[test]
fn reflect_returns_an_error_when_the_translator_panics() {
    if !in_child("ffi_tests::reflect_returns_an_error_when_the_translator_panics") {
        return;
    }
    const PRODUCT: &str = include_str!("../../translator/src/testdata/arcxe_product_by_row_bytes4.ll");
    let wide = PRODUCT.replacen("%14 = load <4 x float>,", "%14 = load <4294967295 x float>,", 1);
    assert_ne!(wide, PRODUCT);
    let (ll, stage) = (CString::new(wide).unwrap(), CString::new("kernel").unwrap());
    let (mut out, mut out_len) = (std::ptr::null_mut(), 0usize);
    let mut err = [0 as c_char; 512];
    let rc = nvmtl_reflect(ll.as_ptr(), stage.as_ptr(), &mut out, &mut out_len, err.as_mut_ptr(), err.len());
    refused_as_a_panic(rc, &err, "attempt to multiply with overflow");
}

// A table entry whose byte offset plus size does not fit in 32 bits (offset 0xffffffff, size 2) makes
// apply_function_constant_values panic: an overflow in this test build, a slice index out of range in a release one.
#[test]
fn spec_apply_returns_an_error_when_the_translator_panics() {
    if !in_child("ffi_tests::spec_apply_returns_an_error_when_the_translator_panics") {
        return;
    }
    // a SPIR-V header and nothing else
    let spv: Vec<u8> = [0x0723_0203u32, 0x0001_0000, 0, 1, 0].iter().flat_map(|w| w.to_le_bytes()).collect();
    // one entry: function-constant index 0, lane 0, SpecId 1, size 2, byte offset 0xffffffff
    let table: Vec<u8> = [0u32, 0, 1, 2, 0xffff_ffff].iter().flat_map(|w| w.to_le_bytes()).collect();
    let (indices, sizes, payload) = ([0u32], [4u32], [1u8, 2, 3, 4]);
    let payloads = [payload.as_ptr()];
    let (mut out, mut out_len) = (std::ptr::null_mut(), 0usize);
    let mut err = [0 as c_char; 512];
    let rc = nvmtl_spec_apply(spv.as_ptr(), spv.len(), table.as_ptr(), table.len(), indices.as_ptr(), sizes.as_ptr(),
                              payloads.as_ptr(), 1, &mut out, &mut out_len, err.as_mut_ptr(), err.len());
    refused_as_a_panic(rc, &err, "attempt to add with overflow");
}
