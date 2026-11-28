use super::ir::{LlType, LlValue, TypedValue};
use super::*;
use crate::meta;

pub fn emit_vulkan_spirv(san_ll: &str) -> Result<Vec<u8>, String> {
    let kern = meta::parse_air_kernel_meta(san_ll);
    let entry_name = meta::entry_name(san_ll, "kernel");
    Ok(emit_vulkan_spirv_with_sidecar(
        san_ll,
        kern.as_ref(),
        entry_name.as_deref(),
        kern.as_ref().map(|meta| &meta.buffer_layouts),
    )?
    .into_bytes())
}

#[cfg(test)]
pub(in crate::native) fn emit_vulkan_spirv_from_typed_blocks(
    function_shell: &str,
    blocks: Vec<crate::native::cfg::BodyBlock>,
) -> Result<Vec<u8>, String> {
    let mut parsed = LlModule::parse(function_shell)?;
    let [function] = parsed.functions.as_mut_slice() else {
        return Err(format!(
            "native emitter: typed-block test adapter needs exactly one function, got {}",
            parsed.functions.len()
        ));
    };
    function.blocks = blocks;
    Ok(finalize_emission(Emitter::new(parsed), None, function_shell)?.into_bytes())
}

pub(crate) fn emit_vulkan_spirv_with_sidecar(
    san_ll: &str,
    kern: Option<&meta::KernMeta>,
    entry_name: Option<&str>,
    buffer_layouts: Option<&HashMap<u32, meta::AirType>>,
) -> Result<crate::emit_sidecar::EmittedSpirv, String> {
    emit_vulkan_spirv_with_outcome(san_ll, kern, entry_name, buffer_layouts)
        .map_err(|failure| failure.error)
}

pub(crate) fn emit_vulkan_spirv_with_outcome(
    san_ll: &str,
    kern: Option<&meta::KernMeta>,
    entry_name: Option<&str>,
    buffer_layouts: Option<&HashMap<u32, meta::AirType>>,
) -> Result<crate::emit_sidecar::EmittedSpirv, crate::emit_sidecar::EmissionFailure> {
    emit_vulkan_spirv_inner(san_ll, false, kern, entry_name, buffer_layouts)
}

pub fn emit_vulkan_spirv_with_primitive_phi_metadata(san_ll: &str) -> Result<Vec<u8>, String> {
    let kern = meta::parse_air_kernel_meta(san_ll);
    let entry_name = meta::entry_name(san_ll, "kernel");
    Ok(emit_vulkan_spirv_with_primitive_phi_metadata_sidecar(
        san_ll,
        kern.as_ref(),
        entry_name.as_deref(),
        kern.as_ref().map(|meta| &meta.buffer_layouts),
    )?
    .into_bytes())
}

pub(crate) fn emit_vulkan_spirv_with_primitive_phi_metadata_sidecar(
    san_ll: &str,
    kern: Option<&meta::KernMeta>,
    entry_name: Option<&str>,
    buffer_layouts: Option<&HashMap<u32, meta::AirType>>,
) -> Result<crate::emit_sidecar::EmittedSpirv, String> {
    emit_vulkan_spirv_inner(san_ll, true, kern, entry_name, buffer_layouts)
        .map_err(|failure| failure.error)
}

// ArcXe (2026-11-15, stage 16): the beginning of the message of an emission that was refused because the function reads or
// writes memory through a pointer the emitter gave a placeholder (Emitter::note_placeholder_access). The rest of
// the message holds "an unmodeled pointer placeholder", which makes the loop below try the module with its
// internal calls inlined, as it does for a store through such a pointer.
pub(crate) const PLACEHOLDER_ACCESS_ERROR: &str = "native emitter: memory behind a placeholder";

fn emit_vulkan_spirv_inner(
    san_ll: &str,
    primitive_phi_metadata: bool,
    kern: Option<&meta::KernMeta>,
    entry_name: Option<&str>,
    buffer_layouts: Option<&HashMap<u32, meta::AirType>>,
) -> Result<crate::emit_sidecar::EmittedSpirv, crate::emit_sidecar::EmissionFailure> {
    let retry_debug = crate::env_vars::retry_debug();
    if retry_debug {
        eprintln!("[retry-debug] native emit: AIR normalizations start");
    }
    let san_ll = super::lower_air_text(san_ll);
    let san_ll = vec_scalar_merge::lower_vector_scalar_pointer_merge(&san_ll);
    let pointer_consumers = inline::inline_pointer_select_consumers(&san_ll, entry_name);
    let san_ll = pointer_consumers.source;
    if retry_debug {
        eprintln!("[retry-debug] native emit: AIR normalizations complete; typed parse start");
    }
    // ArcXe (2026-11-15, stage 16): a kernel that reads memory through pointers the ordinary model cannot follow
    // (Metal Performance Shaders' matrix multiplication: pointers to floats stepped by bytes around two nested
    // loops, through phis of the cast pointers) was emitted with zeroes for those reads. The emission is refused
    // now (Emitter::note_placeholder_access), and a kernel that is refused for that is constructed with the
    // device-address model instead, in which every buffer pointer is an address on the card and the reads are
    // real. Whether that happens is decided by kernel_needs_forced_device_addresses, which the reflection asks
    // as well (native::requires_device_address_model_for_source): a module built on device addresses reads its
    // buffers' addresses from a table, and the reflection has to name that table.
    let forced = kern.is_some()
        && !crate::env_vars::allow_placeholder_reads()
        && kernel_needs_forced_device_addresses(
            &san_ll,
            primitive_phi_metadata,
            kern,
            entry_name,
            pointer_consumers.requires_relooper,
        );
    if retry_debug && forced {
        eprintln!(
            "[retry-debug] native emit: memory behind placeholder pointers; the device-address model is forced"
        );
    }
    emit_normalized_air_text(
        san_ll,
        primitive_phi_metadata,
        kern,
        entry_name,
        buffer_layouts,
        pointer_consumers.requires_relooper,
        forced,
    )
}

// ArcXe (2026-11-15, stage 16): does the kernel only translate truthfully with the device-address model forced? Yes if
// its ordinary emission is refused because it reads or writes memory behind placeholder pointers and the
// emission with the device-address model is not refused for that. The answer is a property of the normalized
// source, so the emission and the reflection get the same one; it is kept per source, because the reflection
// asks before or after the translation and either would otherwise emit the kernel an extra time.
pub(super) fn kernel_needs_forced_device_addresses(
    normalized_ll: &str,
    primitive_phi_metadata: bool,
    kern: Option<&meta::KernMeta>,
    entry_name: Option<&str>,
    requires_relooper: bool,
) -> bool {
    use std::hash::{Hash, Hasher};
    use std::sync::{Mutex, OnceLock};
    static ANSWERS: OnceLock<Mutex<std::collections::HashMap<(u64, usize, bool, bool), bool>>> =
        OnceLock::new();
    if !module_has_pointer_merges(normalized_ll) {
        return false;
    }
    let mut hasher = std::collections::hash_map::DefaultHasher::new();
    normalized_ll.hash(&mut hasher);
    entry_name.hash(&mut hasher);
    let key = (
        hasher.finish(),
        normalized_ll.len(),
        primitive_phi_metadata,
        requires_relooper,
    );
    let answers = ANSWERS.get_or_init(|| Mutex::new(std::collections::HashMap::new()));
    if let Some(answer) = answers
        .lock()
        .ok()
        .and_then(|answers| answers.get(&key).copied())
    {
        return answer;
    }
    let refused_for_placeholders = |forced: bool| {
        emit_normalized_air_text(
            normalized_ll.to_string(),
            primitive_phi_metadata,
            kern,
            entry_name,
            None,
            requires_relooper,
            forced,
        )
        .err()
        .is_some_and(|failure| {
            let refused = failure.error.contains(PLACEHOLDER_ACCESS_ERROR);
            if refused && crate::env_vars::retry_debug() {
                eprintln!(
                    "[retry-debug] native emit: with device addresses {forced}: {}",
                    failure.error
                );
            }
            refused
        })
    };
    // Refused as it is, for placeholders; and with device addresses not refused for them (it is emitted, or it
    // is refused for something else, which the translation will then report).
    let answer = refused_for_placeholders(false) && !refused_for_placeholders(true);
    if let Ok(mut answers) = answers.lock() {
        if answers.len() >= 4096 {
            answers.clear();
        }
        answers.insert(key, answer);
    }
    answer
}

// A placeholder that memory is read through comes from a pointer the emitter lost track of, and what loses it is
// a pointer that is not an address computed from an argument in a straight line: a phi or a select of pointers, a
// pointer made from an integer, a pointer read from memory. A module without any of them is not emitted an extra
// time to find out. (The emission and the reflection both ask here, so they agree whatever this says; what it
// leaves out is refused, not forced.)
pub(super) fn module_has_pointer_merges(normalized_ll: &str) -> bool {
    normalized_ll.lines().any(|line| {
        let Some((_, rest)) = line.trim_start().split_once(" = ") else {
            return false;
        };
        let pointer_typed = |text: &str| {
            text.contains('*') || text.split_whitespace().any(|word| word == "ptr")
        };
        if let Some(phi) = rest.strip_prefix("phi ") {
            pointer_typed(phi.split('[').next().unwrap_or(phi))
        } else if let Some(load) = rest.strip_prefix("load ") {
            // load <type>, <pointer type> %from: the type that is loaded
            let load = load.strip_prefix("volatile ").unwrap_or(load);
            pointer_typed(load.split(',').next().unwrap_or(load))
        } else if let Some(select) = rest.strip_prefix("select ") {
            // select i1 %c, <type> %a, <type> %b: the type of the first arm.
            select
                .splitn(3, ',')
                .nth(1)
                .is_some_and(|arm| pointer_typed(arm.rsplit_once(' ').map_or(arm, |(ty, _)| ty)))
        } else {
            rest.starts_with("inttoptr ")
        }
    })
}

fn emit_normalized_air_text(
    san_ll: String,
    primitive_phi_metadata: bool,
    kern: Option<&meta::KernMeta>,
    entry_name: Option<&str>,
    buffer_layouts: Option<&HashMap<u32, meta::AirType>>,
    requires_relooper: bool,
    force_device_addresses: bool,
) -> Result<crate::emit_sidecar::EmittedSpirv, crate::emit_sidecar::EmissionFailure> {
    let retry_debug = crate::env_vars::retry_debug();
    let mut source = san_ll;
    let mut spliced_calls = 0usize;
    let mut first_failure = None;
    let mut inlined_all = false;
    for _ in 0..MAX_CURSOR_CALL_SPLICES {
        let failure = match emit_lowered_air_text(
            &source,
            primitive_phi_metadata,
            kern,
            entry_name,
            buffer_layouts,
            requires_relooper || spliced_calls > 0,
            force_device_addresses,
        ) {
            Ok(emitted) => return Ok(emitted),
            Err(failure) => failure,
        };
        let whole_inline = failure.rejected.cursor_call_sites.is_empty()
            && !inlined_all
            && failure.error.contains("an unmodeled pointer placeholder");
        let Some(spliced) = (if whole_inline {
            inlined_all = true;
            inline::inline_all_internal_calls(&source)
        } else if failure.rejected.cursor_call_sites.is_empty() {
            None
        } else {
            inline::inline_cursor_call_sites(&source, &failure.rejected.cursor_call_sites)
        }) else {
            return Err(match first_failure {
                None => failure,
                Some(error) => crate::emit_sidecar::EmissionFailure {
                    error: format!(
                        "{error}; with {spliced_calls} refused call(s) spliced: {}",
                        failure.error
                    ),
                    rejected: failure.rejected,
                },
            });
        };
        spliced_calls += failure.rejected.cursor_call_sites.len().max(usize::from(whole_inline));
        first_failure.get_or_insert(failure.error);
        if retry_debug {
            eprintln!(
                "[retry-debug] native emit: retrying with {spliced_calls} cursor call site(s) spliced"
            );
        }
        source = spliced;
    }
    Err(crate::emit_sidecar::EmissionFailure::from_error(format!(
        "native emitter: more than {MAX_CURSOR_CALL_SPLICES} helper calls carry a \
         descriptor-relative byte cursor that cannot cross the call"
    )))
}

const MAX_CURSOR_CALL_SPLICES: usize = 32;

fn emit_lowered_air_text(
    san_ll: &str,
    primitive_phi_metadata: bool,
    kern: Option<&meta::KernMeta>,
    entry_name: Option<&str>,
    buffer_layouts: Option<&HashMap<u32, meta::AirType>>,
    requires_relooper: bool,
    force_device_addresses: bool,
) -> Result<crate::emit_sidecar::EmittedSpirv, crate::emit_sidecar::EmissionFailure> {
    let retry_debug = crate::env_vars::retry_debug();
    let san_ll = san_ll.to_string();
    let mut parsed = if primitive_phi_metadata {
        LlModule::parse_with_primitive_phi_metadata_and_stage_meta(&san_ll, kern, entry_name)
    } else {
        LlModule::parse_with_stage_meta(&san_ll, kern, entry_name)
    }
    .map_err(crate::emit_sidecar::EmissionFailure::from_error)?;
    // ArcXe (2026-11-15, stage 16): or the caller found that the kernel reads memory behind placeholders without it.
    let requires_device_addresses =
        force_device_addresses || requires_device_address_model(&parsed);
    if retry_debug {
        eprintln!(
            "[retry-debug] native emit: requires_device_addresses={requires_device_addresses}"
        );
    }
    let raw_layout_params = if requires_device_addresses {
        HashSet::default()
    } else {
        parsed
            .functions
            .iter()
            .find(|function| entry_name.is_some_and(|entry| function.name == entry))
            .into_iter()
            .flat_map(|function| 0..function.params.len())
            .filter_map(|index| {
                parsed
                    .entry_param_requires_raw_layout(entry_name, index as u32)
                    .then_some(index as u32)
            })
            .collect::<HashSet<_>>()
    };
    let flat_raw_interface_params = parsed
        .functions
        .iter()
        .find(|function| entry_name.is_some_and(|entry| function.name == entry))
        .into_iter()
        .flat_map(|function| function.params.iter().enumerate())
        .filter_map(|(index, (name, _))| {
            parsed
                .call_connected_raw_params
                .contains(&(entry_name?.to_owned(), name.clone()))
                .then_some(index as u32)
        })
        .chain(raw_layout_params.iter().copied())
        .collect::<HashSet<_>>();
    if !raw_layout_params.is_empty() {
        mark_entry_buffer_params_raw(&mut parsed, entry_name, &raw_layout_params);
        parsed.propagate_raw_buffer_params();
    }
    if requires_device_addresses {
        if let Some(error) = parsed
            .functions
            .iter()
            .flat_map(|function| function.carrier_insts())
            .filter_map(|inst| inst.value_call_error().as_deref())
            .find(|error| error.contains("unsupported indirect call through function pointer"))
        {
            return Err(crate::emit_sidecar::EmissionFailure::from_error(
                error.to_string(),
            ));
        }
    }
    if requires_device_addresses {
        mark_all_device_buffers_raw(&mut parsed, false);
    }
    if retry_debug {
        eprintln!("[retry-debug] native emit: typed parse complete; emission start");
    }
    let mut emitter = Emitter::new(parsed);
    if requires_device_addresses {
        emitter = emitter.with_bda_device_pointers();
    }
    if requires_relooper {
        emitter = emitter.with_relooper_feed();
    }
    let mut emitted = finalize_emission_outcome(emitter, buffer_layouts, &san_ll)?;
    emitted
        .sidecar
        .flat_raw_buffer_params
        .extend(flat_raw_interface_params);
    Ok(emitted)
}

fn pointer_parameter_roots(function: &ir::LlFunction, value: &str) -> HashSet<usize> {
    let params = function
        .params
        .iter()
        .enumerate()
        .filter(|(_, (_, ty))| matches!(ty, LlType::Ptr(1)))
        .map(|(index, (name, _))| (name.as_str(), index))
        .collect::<HashMap<_, _>>();
    let mut roots = HashSet::default();
    let mut pending = vec![value.to_string()];
    let mut seen = HashSet::default();
    while let Some(name) = pending.pop() {
        if !seen.insert(name.clone()) {
            continue;
        }
        if let Some(index) = params.get(name.as_str()) {
            roots.insert(*index);
            continue;
        }
        let Some(inst) = function
            .carrier_insts()
            .find(|inst| inst.result.as_deref() == Some(name.as_str()))
        else {
            continue;
        };
        if let Some(gep) = inst.gep().as_deref() {
            if let LlValue::Local(base) = &gep.base.value {
                pending.push(base.clone());
            }
        } else if let Some((_, base)) = inst.identity_ptr_bitcast() {
            pending.push(base.to_string());
        } else if inst.opcode == "freeze"
            || inst.phi_incoming().is_some()
            || inst.select_arms().is_some()
        {
            inst.visit_uses(|source| pending.push(source.to_string()));
        }
    }
    roots
}

pub(super) fn requires_device_address_model(parsed: &LlModule) -> bool {
    fn local_is(value: &LlValue, values: &HashSet<String>) -> bool {
        matches!(value, LlValue::Local(name) if values.contains(name))
    }

    fn is_constant_index(value: &LlValue) -> bool {
        matches!(
            value,
            LlValue::Zero | LlValue::Int(_) | LlValue::SignedInt(_) | LlValue::Hex(_)
        )
    }

    fn gep_reaches_float(source: &LlType, indices: &[TypedValue]) -> bool {
        let mut current = source.clone();
        for index in indices.iter().skip(1) {
            current = match current {
                LlType::Array(element, _) | LlType::Vector(element, _) => *element,
                LlType::Struct(fields) => {
                    let member = match index.value {
                        LlValue::Int(value) | LlValue::Hex(value) => usize::try_from(value).ok(),
                        LlValue::SignedInt(value) => usize::try_from(value).ok(),
                        LlValue::Zero => Some(0),
                        _ => None,
                    };
                    let Some(field) = member.and_then(|member| fields.get(member)).cloned() else {
                        return false;
                    };
                    field
                }
                _ => return false,
            };
        }
        current == LlType::Float
    }

    let functions_by_name = parsed
        .functions
        .iter()
        .map(|function| (function.name.as_str(), function))
        .collect::<HashMap<_, _>>();
    let has_device_buffer_array =
        parsed
            .metadata_data_buffer_params
            .iter()
            .any(|(function_name, parameter_name)| {
                parsed.functions.iter().any(|function| {
                    function.name == *function_name
                        && function.params.iter().any(|(name, ty)| {
                            name == parameter_name && matches!(ty, LlType::Ptr(0))
                        })
                })
            });

    for function in &parsed.functions {
        let aliases = function
            .carrier_insts()
            .filter_map(|inst| inst.identity_ptr_bitcast())
            .map(|(result, base)| (result.to_string(), base.to_string()))
            .collect::<HashMap<_, _>>();
        for inst in function.carrier_insts() {
            let Some(call) = inst.call().as_deref() else {
                continue;
            };
            if !call.callee.starts_with("air.atomic.global") || !call.callee.ends_with(".i32") {
                continue;
            }
            let Some(LlValue::Local(argument)) = call.args.first().map(|arg| &arg.value) else {
                continue;
            };
            let mut root = argument;
            let mut seen = HashSet::default();
            while seen.insert(root.clone()) {
                let Some(base) = aliases.get(root) else {
                    break;
                };
                root = base;
            }
            let inferred_float = parsed
                .ptr_pointees
                .get(&(function.name.clone(), root.clone()))
                .or_else(|| {
                    parsed
                        .metadata_primitive_buffer_pointees
                        .get(&(function.name.clone(), root.clone()))
                })
                .is_some_and(|pointee| matches!(pointee, LlType::Float));
            let gep_float = function.carrier_insts().any(|inst| {
                inst.result.as_ref() == Some(root)
                    && inst
                        .gep()
                        .as_deref()
                        .is_some_and(|gep| gep_reaches_float(&gep.source_ty, &gep.indices))
            });
            if inferred_float || gep_float {
                return true;
            }
        }
    }

    let mut address_consuming_params = HashSet::<(String, usize)>::default();
    for function in &parsed.functions {
        for (index, (param, ty)) in function.params.iter().enumerate() {
            if !matches!(ty, LlType::Ptr(1)) {
                continue;
            }
            let consumed = function.carrier_insts().any(|inst| {
                inst.gep().as_deref().is_some_and(
                    |gep| matches!(&gep.base.value, LlValue::Local(name) if name == param),
                ) || inst.load().as_deref().is_some_and(
                    |load| matches!(&load.ptr.value, LlValue::Local(name) if name == param),
                ) || inst.store().as_deref().is_some_and(
                    |(_, pointer)| matches!(&pointer.value, LlValue::Local(name) if name == param),
                ) || inst.call().as_deref().is_some_and(|call| {
                    call.callee.starts_with("air.atomic.global")
                        && call
                            .args
                            .iter()
                            .any(|arg| matches!(&arg.value, LlValue::Local(name) if name == param))
                })
            });
            if consumed {
                address_consuming_params.insert((function.name.clone(), index));
            }
        }
    }
    let mut changed = true;
    while changed {
        changed = false;
        for function in &parsed.functions {
            let params = function
                .params
                .iter()
                .enumerate()
                .map(|(index, (name, _))| (name.as_str(), index))
                .collect::<HashMap<_, _>>();
            for inst in function.carrier_insts() {
                let Some(call) = inst.call().as_deref() else {
                    continue;
                };
                if !functions_by_name.contains_key(call.callee.as_str()) {
                    continue;
                }
                for (callee_index, arg) in call.args.iter().enumerate() {
                    if !address_consuming_params.contains(&(call.callee.clone(), callee_index)) {
                        continue;
                    }
                    let LlValue::Local(argument) = &arg.value else {
                        continue;
                    };
                    let Some(caller_index) = params.get(argument.as_str()).copied() else {
                        continue;
                    };
                    if address_consuming_params.insert((function.name.clone(), caller_index)) {
                        changed = true;
                    }
                }
            }
        }
    }

    let mut atomic_consuming_params = HashSet::<(String, usize)>::default();
    for function in &parsed.functions {
        for inst in function.carrier_insts() {
            let Some(call) = inst.call().as_deref() else {
                continue;
            };
            if !call.callee.starts_with("air.atomic.global") {
                continue;
            }
            for arg in &call.args {
                let LlValue::Local(argument) = &arg.value else {
                    continue;
                };
                atomic_consuming_params.extend(
                    pointer_parameter_roots(function, argument)
                        .into_iter()
                        .map(|index| (function.name.clone(), index)),
                );
            }
        }
    }
    let mut changed = true;
    while changed {
        changed = false;
        for function in &parsed.functions {
            for inst in function.carrier_insts() {
                let Some(call) = inst.call().as_deref() else {
                    continue;
                };
                if !functions_by_name.contains_key(call.callee.as_str()) {
                    continue;
                }
                for (callee_index, arg) in call.args.iter().enumerate() {
                    if !atomic_consuming_params.contains(&(call.callee.clone(), callee_index)) {
                        continue;
                    }
                    let LlValue::Local(argument) = &arg.value else {
                        continue;
                    };
                    for caller_index in pointer_parameter_roots(function, argument) {
                        if atomic_consuming_params.insert((function.name.clone(), caller_index)) {
                            changed = true;
                        }
                    }
                }
            }
        }
    }

    if atomic_consuming_params
        .iter()
        .any(|(function_name, index)| {
            functions_by_name
                .get(function_name.as_str())
                .and_then(|function| function.params.get(*index))
                .is_some_and(|(name, ty)| {
                    matches!(ty, LlType::Ptr(1))
                        && parsed
                            .metadata_primitive_buffer_pointees
                            .get(&(function_name.clone(), name.clone()))
                            .is_some_and(|pointee| matches!(pointee, LlType::Float))
                })
        })
    {
        return true;
    }

    for function in &parsed.functions {
        let generic_device_address_bases = function
            .carrier_insts()
            .filter_map(|inst| inst.gep().as_deref())
            .filter(|gep| matches!(gep.source_ty, LlType::Ptr(1)))
            .filter_map(|gep| match &gep.base.value {
                LlValue::Local(name) => Some(name.clone()),
                _ => None,
            })
            .collect::<HashSet<_>>();
        let mut argument_buffer_addresses = function
            .carrier_insts()
            .filter(|inst| matches!(inst.result_ty.as_ref(), Some(LlType::Ptr(1 | 2))))
            .filter(|inst| {
                inst.load()
                    .as_deref()
                    .is_some_and(|load| matches!(load.ptr.ty, LlType::Ptr(2)))
            })
            .filter_map(|inst| inst.result.clone())
            .collect::<HashSet<_>>();
        let mut changed = true;
        while changed {
            changed = false;
            for inst in function.carrier_insts() {
                let Some(result) = inst.result.as_ref() else {
                    continue;
                };
                if argument_buffer_addresses.contains(result)
                    || !matches!(inst.result_ty.as_ref(), Some(LlType::Ptr(1 | 2)))
                {
                    continue;
                }
                if matches!(
                    inst.opcode.as_str(),
                    "bitcast" | "freeze" | "phi" | "select"
                ) {
                    let mut source_is_address = false;
                    inst.visit_uses(|name| {
                        source_is_address |= argument_buffer_addresses.contains(name)
                    });
                    if source_is_address {
                        argument_buffer_addresses.insert(result.clone());
                        changed = true;
                    }
                }
            }
        }
        if function.carrier_insts().any(|inst| {
            inst.gep()
                .as_deref()
                .is_some_and(|gep| local_is(&gep.base.value, &argument_buffer_addresses))
                || inst
                    .load()
                    .as_deref()
                    .is_some_and(|load| local_is(&load.ptr.value, &argument_buffer_addresses))
                || inst.store().as_deref().is_some_and(|(_, pointer)| {
                    local_is(&pointer.value, &argument_buffer_addresses)
                })
                || inst.call().as_deref().is_some_and(|call| {
                    call.args.iter().enumerate().any(|(index, arg)| {
                        local_is(&arg.value, &argument_buffer_addresses)
                            && (call.callee.starts_with("air.atomic.global")
                                || address_consuming_params.contains(&(call.callee.clone(), index)))
                    })
                })
        }) {
            return true;
        }

        let mut raw_param_offsets = function
            .params
            .iter()
            .filter(|(name, ty)| {
                matches!(ty, LlType::Ptr(1))
                    && parsed
                        .raw_buffer_params
                        .contains(&(function.name.clone(), name.clone()))
            })
            .map(|(name, _)| (name.clone(), false))
            .collect::<HashMap<_, _>>();
        let mut changed = true;
        while changed {
            changed = false;
            for inst in function.carrier_insts() {
                let Some(result) = inst.result.as_ref() else {
                    continue;
                };
                if raw_param_offsets.contains_key(result) {
                    continue;
                }
                let derived = if let Some(gep) = inst.gep().as_deref() {
                    let LlValue::Local(base) = &gep.base.value else {
                        continue;
                    };
                    raw_param_offsets.get(base).copied().map(|dynamic| {
                        dynamic
                            || gep
                                .indices
                                .iter()
                                .any(|index| !is_constant_index(&index.value))
                    })
                } else if let Some((_, base)) = inst.identity_ptr_bitcast() {
                    raw_param_offsets.get(base).copied()
                } else {
                    None
                };
                if let Some(dynamic) = derived {
                    raw_param_offsets.insert(result.clone(), dynamic);
                    changed = true;
                }
            }
        }
        if function.carrier_insts().any(|inst| {
            inst.call().as_deref().is_some_and(|call| {
                !call.callee.starts_with("air.")
                    && !call.callee.starts_with("llvm.")
                    && call.args.iter().enumerate().any(|(index, arg)| {
                        atomic_consuming_params.contains(&(call.callee.clone(), index))
                            && matches!(
                                &arg.value,
                                LlValue::Local(name)
                                    if raw_param_offsets.get(name) == Some(&true)
                            )
                    })
            })
        }) {
            return true;
        }

        let mut addresses = function
            .carrier_insts()
            .filter(|inst| {
                matches!(inst.result_ty.as_ref(), Some(LlType::Ptr(1)))
                    || (matches!(inst.result_ty.as_ref(), Some(LlType::Ptr(0)))
                        && inst
                            .result
                            .as_ref()
                            .is_some_and(|name| generic_device_address_bases.contains(name)))
            })
            .filter(|inst| {
                if inst.opcode == "load" {
                    return inst.load().as_deref().is_some_and(|load| {
                        matches!(load.ptr.ty, LlType::Ptr(1)) || has_device_buffer_array
                    });
                }
                if inst.opcode != "inttoptr" {
                    return false;
                }
                inst.operands
                    .first()
                    .and_then(|operand| operand.as_typed_value())
                    .is_some_and(|source| {
                        !matches!(
                            source.value,
                            LlValue::Zero
                                | LlValue::Int(0)
                                | LlValue::SignedInt(0)
                                | LlValue::Hex(0)
                        )
                    })
            })
            .filter_map(|inst| inst.result.clone())
            .collect::<HashSet<_>>();
        if addresses.is_empty() {
            continue;
        }

        let mut changed = true;
        while changed {
            changed = false;
            for inst in function.carrier_insts() {
                let Some(result) = inst.result.as_ref() else {
                    continue;
                };
                if addresses.contains(result)
                    || !matches!(
                        inst.result_ty.as_ref(),
                        Some(LlType::Ptr(0) | LlType::Ptr(1))
                    )
                {
                    continue;
                }
                let forwards_address = inst.opcode == "bitcast"
                    || inst.opcode == "freeze"
                    || inst.opcode == "phi"
                    || inst.opcode == "select";
                if forwards_address {
                    let mut source_is_address = false;
                    inst.visit_uses(|name| source_is_address |= addresses.contains(name));
                    if source_is_address {
                        addresses.insert(result.clone());
                        changed = true;
                    }
                }
            }
        }

        for inst in function.carrier_insts() {
            if inst
                .gep()
                .as_deref()
                .is_some_and(|gep| local_is(&gep.base.value, &addresses))
                || inst
                    .load()
                    .as_deref()
                    .is_some_and(|load| local_is(&load.ptr.value, &addresses))
                || inst.store().as_deref().is_some_and(|(value, pointer)| {
                    local_is(&value.value, &addresses) || local_is(&pointer.value, &addresses)
                })
            {
                return true;
            }

            let Some(call) = inst.call().as_deref() else {
                continue;
            };
            let consumes_address = call.callee == "mtl.force_not_checked.load.i64.p1"
                || call.callee == "air.get_data_pointer_instance_acceleration_structure"
                || call.callee.starts_with("air.atomic.global")
                || (!call.callee.starts_with("air.") && !call.callee.starts_with("llvm."));
            if consumes_address && call.args.iter().any(|arg| local_is(&arg.value, &addresses)) {
                return true;
            }
        }
    }
    false
}

fn finalize_emission(
    emitter: Emitter,
    buffer_layouts: Option<&HashMap<u32, meta::AirType>>,
    san_ll: &str,
) -> Result<crate::emit_sidecar::EmittedSpirv, String> {
    finalize_emission_outcome(emitter, buffer_layouts, san_ll).map_err(|failure| failure.error)
}

fn finalize_all_buffers_raw_emission(
    emitter: Emitter,
    buffer_layouts: Option<&HashMap<u32, meta::AirType>>,
    san_ll: &str,
) -> Result<crate::emit_sidecar::EmittedSpirv, String> {
    let mut emitted = finalize_emission(emitter, buffer_layouts, san_ll)?;
    emitted.sidecar.all_device_buffers_raw = true;
    Ok(emitted)
}

fn finalize_emission_outcome(
    emitter: Emitter,
    buffer_layouts: Option<&HashMap<u32, meta::AirType>>,
    san_ll: &str,
) -> Result<crate::emit_sidecar::EmittedSpirv, crate::emit_sidecar::EmissionFailure> {
    let air_data_layout = crate::layout::AirDataLayout::from_ir(san_ll)
        .map_err(crate::emit_sidecar::EmissionFailure::from_error)?;
    let (mut module, sidecar) =
        emitter.emit_with_sidecar(buffer_layouts, air_data_layout.as_ref())?;
    add_native_module_capabilities(&mut module);
    Ok(crate::emit_sidecar::EmittedSpirv { module, sidecar })
}

pub fn emit_vulkan_spirv_all_buffers_raw(san_ll: &str) -> Result<Vec<u8>, String> {
    let kern = meta::parse_air_kernel_meta(san_ll);
    let entry_name = meta::entry_name(san_ll, "kernel");
    Ok(emit_vulkan_spirv_all_buffers_raw_with_sidecar(
        san_ll,
        kern.as_ref(),
        entry_name.as_deref(),
        kern.as_ref().map(|meta| &meta.buffer_layouts),
        &HashSet::default(),
        &HashSet::default(),
    )?
    .into_bytes())
}

pub(crate) fn emit_vulkan_spirv_all_buffers_raw_with_sidecar(
    san_ll: &str,
    kern: Option<&meta::KernMeta>,
    entry_name: Option<&str>,
    buffer_layouts: Option<&HashMap<u32, meta::AirType>>,
    known_ordinary_plan_rejections: &HashSet<String>,
    known_ownership_plan_rejections: &HashSet<String>,
) -> Result<crate::emit_sidecar::EmittedSpirv, String> {
    let san_ll = vec_scalar_merge::lower_vector_scalar_pointer_merge(san_ll);
    let mut parsed = LlModule::parse_with_stage_meta(&san_ll, kern, entry_name)?;
    // ArcXe (2026-11-15): in the retry that reads argument-buffer samplers from the sampler heap
    // (crate::with_argument_buffer_samplers) this construction comes first and its result is taken as it is. It
    // did not follow device pointers, so a function that samples with a sampler of its argument buffer AND reads
    // through a buffer pointer of the same argument buffer (`m.tex.sample(m.smp, uv) + m.tints[1]`) came out
    // valid and wrong: the load through the pointer was a null constant. If the module needs the device-address
    // model, the retry's raw construction is given it, as the ordinary emission and the relooper-fed raw one are.
    // Outside the retry nothing changes.
    let follow_device_pointers =
        crate::raw_buffers_first_on() && requires_device_address_model(&parsed);
    mark_all_device_buffers_raw(&mut parsed, false);
    let mut emitter = Emitter::new(parsed).with_known_plan_rejections(
        known_ordinary_plan_rejections,
        known_ownership_plan_rejections,
    );
    if follow_device_pointers {
        emitter = emitter.with_bda_device_pointers();
    }
    finalize_all_buffers_raw_emission(emitter, buffer_layouts, &san_ll)
}

pub fn emit_vulkan_spirv_all_buffers_raw_with_workgroup(san_ll: &str) -> Result<Vec<u8>, String> {
    let kern = meta::parse_air_kernel_meta(san_ll);
    let entry_name = meta::entry_name(san_ll, "kernel");
    Ok(emit_vulkan_spirv_all_buffers_raw_with_workgroup_sidecar(
        san_ll,
        kern.as_ref(),
        entry_name.as_deref(),
        kern.as_ref().map(|meta| &meta.buffer_layouts),
        &HashSet::default(),
        &HashSet::default(),
    )?
    .into_bytes())
}

pub(crate) fn emit_vulkan_spirv_all_buffers_raw_with_workgroup_sidecar(
    san_ll: &str,
    kern: Option<&meta::KernMeta>,
    entry_name: Option<&str>,
    buffer_layouts: Option<&HashMap<u32, meta::AirType>>,
    known_ordinary_plan_rejections: &HashSet<String>,
    known_ownership_plan_rejections: &HashSet<String>,
) -> Result<crate::emit_sidecar::EmittedSpirv, String> {
    let san_ll = vec_scalar_merge::lower_vector_scalar_pointer_merge(san_ll);
    let mut parsed = LlModule::parse_with_stage_meta(&san_ll, kern, entry_name)?;
    mark_all_device_buffers_raw(&mut parsed, true);
    finalize_all_buffers_raw_emission(
        Emitter::new(parsed).with_known_plan_rejections(
            known_ordinary_plan_rejections,
            known_ownership_plan_rejections,
        ),
        buffer_layouts,
        &san_ll,
    )
}

pub fn emit_vulkan_spirv_all_buffers_raw_relooper_feed(san_ll: &str) -> Result<Vec<u8>, String> {
    let kern = meta::parse_air_kernel_meta(san_ll);
    let entry_name = meta::entry_name(san_ll, "kernel");
    Ok(
        emit_vulkan_spirv_all_buffers_raw_relooper_feed_with_sidecar(
            san_ll,
            kern.as_ref(),
            entry_name.as_deref(),
            kern.as_ref().map(|meta| &meta.buffer_layouts),
        )?
        .into_bytes(),
    )
}

pub(crate) fn emit_vulkan_spirv_all_buffers_raw_relooper_feed_with_sidecar(
    san_ll: &str,
    kern: Option<&meta::KernMeta>,
    entry_name: Option<&str>,
    buffer_layouts: Option<&HashMap<u32, meta::AirType>>,
) -> Result<crate::emit_sidecar::EmittedSpirv, String> {
    let san_ll = vec_scalar_merge::lower_vector_scalar_pointer_merge(san_ll);
    let mut parsed = LlModule::parse_with_stage_meta(&san_ll, kern, entry_name)?;
    let requires_device_addresses = requires_device_address_model(&parsed);
    mark_all_device_buffers_raw(&mut parsed, false);
    let mut emitter = Emitter::new(parsed).with_relooper_feed();
    if requires_device_addresses {
        emitter = emitter.with_bda_device_pointers();
    }
    finalize_all_buffers_raw_emission(emitter, buffer_layouts, &san_ll)
}

pub fn emit_vulkan_spirv_all_buffers_raw_bda(san_ll: &str) -> Result<Vec<u8>, String> {
    let kern = meta::parse_air_kernel_meta(san_ll);
    let entry_name = meta::entry_name(san_ll, "kernel");
    Ok(emit_vulkan_spirv_all_buffers_raw_bda_with_sidecar(
        san_ll,
        kern.as_ref(),
        entry_name.as_deref(),
        kern.as_ref().map(|meta| &meta.buffer_layouts),
        &HashSet::default(),
        &HashSet::default(),
    )?
    .into_bytes())
}

pub(crate) fn emit_vulkan_spirv_all_buffers_raw_bda_with_sidecar(
    san_ll: &str,
    kern: Option<&meta::KernMeta>,
    entry_name: Option<&str>,
    buffer_layouts: Option<&HashMap<u32, meta::AirType>>,
    known_ordinary_plan_rejections: &HashSet<String>,
    known_ownership_plan_rejections: &HashSet<String>,
) -> Result<crate::emit_sidecar::EmittedSpirv, String> {
    let san_ll = vec_scalar_merge::lower_vector_scalar_pointer_merge(san_ll);
    let mut parsed = LlModule::parse_with_stage_meta(&san_ll, kern, entry_name)?;
    mark_all_device_buffers_raw(&mut parsed, false);
    finalize_all_buffers_raw_emission(
        Emitter::new(parsed)
            .with_known_plan_rejections(
                known_ordinary_plan_rejections,
                known_ownership_plan_rejections,
            )
            .with_bda_device_pointers(),
        buffer_layouts,
        &san_ll,
    )
}

fn mark_all_device_buffers_raw(parsed: &mut LlModule, include_workgroup: bool) {
    let metadata_buffers = parsed.metadata_data_buffer_params.clone();
    let mut keys = Vec::new();
    for function in &parsed.functions {
        for (name, ty) in &function.params {
            let key = (function.name.clone(), name.clone());
            let raw = matches!(ty, ir::LlType::Ptr(1 | 2))
                || metadata_buffers.contains(&key)
                || (include_workgroup && matches!(ty, ir::LlType::Ptr(3)));
            if raw {
                keys.push(key);
            }
        }
    }
    for key in keys {
        parsed.raw_buffer_params.insert(key);
    }
}

fn mark_entry_buffer_params_raw(
    parsed: &mut LlModule,
    entry_name: Option<&str>,
    params: &HashSet<u32>,
) {
    let Some(entry_name) = entry_name else {
        return;
    };
    let keys = parsed
        .functions
        .iter()
        .find(|function| function.name == entry_name)
        .into_iter()
        .flat_map(|function| {
            function
                .params
                .iter()
                .enumerate()
                .filter_map(move |(index, (name, ty))| {
                    if params.contains(&(index as u32)) && matches!(ty, ir::LlType::Ptr(1 | 2)) {
                        Some((function.name.clone(), name.clone()))
                    } else {
                        None
                    }
                })
        })
        .collect::<Vec<_>>();
    parsed.raw_buffer_params.extend(keys);
}

// ArcXe (2026-11-15): see emit_vulkan_spirv_all_buffers_raw_with_sidecar.
#[cfg(test)]
mod argument_buffer_sampler_and_pointer_tests {
    // struct Mat { texture2d<float> tex [[id(0)]]; sampler smp [[id(1)]]; const device float4 *tints [[id(2)]];
    //              float gain [[id(3)]]; uint which [[id(4)]]; };
    // fragment float4 g_const(VOut in [[stage_in]], const device Mat &m [[buffer(1)]])
    // { return m.tex.sample(m.smp, in.uv) + m.tints[1]; }
    // as Apple's compiler writes it (metalfe-32023.921.5).
    const IR: &str = r#"
; ModuleID = 'air'
source_filename = "g_const"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.0.0"

%struct.Mat = type { %"struct.metal::texture2d", %"struct.metal::sampler", <4 x float> addrspace(1)*, float, i32 }
%"struct.metal::texture2d" = type { %struct._texture_2d_t addrspace(1)* }
%struct._texture_2d_t = type opaque
%"struct.metal::sampler" = type { %struct._sampler_t addrspace(2)* }
%struct._sampler_t = type opaque

; Function Attrs: convergent mustprogress nofree nounwind readonly willreturn
define <4 x float> @g_const(<4 x float> %in.0, <2 x float> %in.1, %struct.Mat addrspace(1)* nocapture noundef readonly align 8 dereferenceable(32) "air-buffer-no-alias" %m) local_unnamed_addr #0 {
entry:
  %agg.tmp.sroa.0.0..sroa_idx = getelementptr inbounds %struct.Mat, %struct.Mat addrspace(1)* %m, i64 0, i32 1, i32 0
  %agg.tmp.sroa.0.0.copyload = load %struct._sampler_t addrspace(2)*, %struct._sampler_t addrspace(2)* addrspace(1)* %agg.tmp.sroa.0.0..sroa_idx, align 8, !tbaa.struct !27, !alias.scope !32
  %t.i = getelementptr inbounds %struct.Mat, %struct.Mat addrspace(1)* %m, i64 0, i32 0, i32 0
  %0 = load %struct._texture_2d_t addrspace(1)*, %struct._texture_2d_t addrspace(1)* addrspace(1)* %t.i, align 8, !tbaa !35, !alias.scope !32
  %1 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture readonly %0, %struct._sampler_t addrspace(2)* nocapture readonly %agg.tmp.sroa.0.0.copyload, <2 x float> %in.1, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0) #2
  %2 = extractvalue { <4 x float>, i8 } %1, 0
  %tints = getelementptr inbounds %struct.Mat, %struct.Mat addrspace(1)* %m, i64 0, i32 2
  %3 = load <4 x float> addrspace(1)*, <4 x float> addrspace(1)* addrspace(1)* %tints, align 8, !tbaa !38, !alias.scope !32
  %arrayidx = getelementptr inbounds <4 x float>, <4 x float> addrspace(1)* %3, i64 1
  %4 = load <4 x float>, <4 x float> addrspace(1)* %arrayidx, align 16, !tbaa !44
  %add = fadd fast <4 x float> %4, %2
  ret <4 x float> %add
}

; Function Attrs: argmemonly convergent mustprogress nofree nounwind readonly willreturn
declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture readonly, %struct._sampler_t addrspace(2)* nocapture readonly, <2 x float>, i1, <2 x i32>, i1, float, float, i32) local_unnamed_addr #1

attributes #0 = { convergent mustprogress nofree nounwind readonly willreturn "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="128" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #1 = { argmemonly convergent mustprogress nofree nounwind readonly willreturn }
attributes #2 = { argmemonly convergent nounwind readonly willreturn }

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
!14 = !{<4 x float> (<4 x float>, <2 x float>, %struct.Mat addrspace(1)*)* @g_const, !15, !17}
!15 = !{!16}
!16 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!17 = !{!18, !19, !20}
!18 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos", !"air.arg_unused"}
!19 = !{i32 1, !"air.fragment_input", !"generated(2uvDv2_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!20 = !{i32 2, !"air.indirect_buffer", !"air.buffer_size", i32 32, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.struct_type_info", !21, !"air.arg_type_size", i32 32, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"Mat", !"air.arg_name", !"m"}
!21 = !{i32 0, i32 8, i32 0, !"texture2d<float, sample>", !"tex", !"air.indirect_argument", !22, i32 8, i32 8, i32 0, !"sampler", !"smp", !"air.indirect_argument", !23, i32 16, i32 8, i32 0, !"float4", !"tints", !"air.indirect_argument", !24, i32 24, i32 4, i32 0, !"float", !"gain", !"air.indirect_argument", !25, i32 28, i32 4, i32 0, !"uint", !"which", !"air.indirect_argument", !26}
!22 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"tex"}
!23 = !{i32 1, !"air.sampler", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"smp"}
!24 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"tints"}
!25 = !{i32 3, !"air.indirect_constant", !"air.location_index", i32 3, i32 1, !"air.arg_type_name", !"float", !"air.arg_name", !"gain"}
!26 = !{i32 4, !"air.indirect_constant", !"air.location_index", i32 4, i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"which"}
!27 = !{i64 0, i64 8, !28}
!28 = !{!29, !29, i64 0}
!29 = !{!"__metal_sampler_t", !30, i64 0}
!30 = !{!"omnipotent char", !31, i64 0}
!31 = !{!"Simple C++ TBAA"}
!32 = !{!33}
!33 = distinct !{!33, !34, !"air-alias-scope-arg(2)"}
!34 = distinct !{!34, !"air-alias-scopes(g_const)"}
!35 = !{!36, !37, i64 0}
!36 = !{!"_ZTSN5metal9texture2dIfLNS_6accessE0ELNS_16memory_coherenceE0EvEE", !37, i64 0}
!37 = !{!"__metal_texture_2d_t", !30, i64 0}
!38 = !{!39, !41, i64 16}
!39 = !{!"_ZTS3Mat", !36, i64 0, !40, i64 8, !41, i64 16, !42, i64 24, !43, i64 28}
!40 = !{!"_ZTSN5metal7samplerE", !29, i64 0}
!41 = !{!"any pointer", !30, i64 0}
!42 = !{!"float", !30, i64 0}
!43 = !{!"int", !30, i64 0}
!44 = !{!30, !30, i64 0}
"#;

    /// How often the module turns an integer into a pointer (OpConvertUToPtr): the reads through `m.tints`.
    fn device_pointer_reads(spv: &[u8]) -> usize {
        let words: Vec<u32> = spv
            .chunks_exact(4)
            .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
            .collect();
        let (mut at, mut n) = (5, 0);
        while at < words.len() {
            let (op, len) = (words[at] & 0xffff, (words[at] >> 16) as usize);
            assert!(len > 0 && at + len <= words.len(), "a module that parses");
            if op == 120 {
                n += 1;
            }
            at += len;
        }
        n
    }

    #[test]
    fn the_sampler_heap_retry_still_reads_through_the_buffer_pointer() {
        let translate = || {
            crate::translate_native_no_retry_constructed_with_options(
                IR,
                crate::passes::Stage::Fragment,
                crate::passes::TransformOptions::default(),
            )
        };
        // as written it fails the way the wrapper retries (a sampler in an argument buffer that also holds a pointer)
        let error = translate().expect_err("the function does not translate as written");
        assert!(error.contains("sampler operand is not a sampler"), "{error}");
        let spv = crate::with_argument_buffer_samplers(translate).expect("the retry translates");
        assert!(
            device_pointer_reads(&spv) > 0,
            "the read through the pointer is gone:\n{}",
            crate::disassemble(&spv).unwrap_or_default()
        );
    }
}

// ArcXe (2026-11-15): a pointer into a buffer that an internal function hands back inside a struct value
// (inline::inline_struct_returned_pointers). The module is the shape of Core Image's stitched kernels, written for
// this test: the kernel's one `void` constant buffer is read as a float and as a float4 at byte offsets, and a pointer
// 112 bytes into it goes into a struct in one function, comes out of it in the kernel and is loaded through in another.
#[cfg(test)]
mod struct_returned_pointer_tests {
    const IR: &str = r#"target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"

%struct.Mat = type { [4 x <4 x float>] }
%struct.Built = type { %struct.Mat addrspace(2)*, <2 x float> }
%struct._texture_2d_t = type opaque

define internal fastcc %struct.Built @built_of(%struct.Mat addrspace(2)* %0, <2 x float> %1) unnamed_addr {
  %3 = insertvalue %struct.Built poison, %struct.Mat addrspace(2)* %0, 0
  %4 = insertvalue %struct.Built %3, <2 x float> %1, 1
  ret %struct.Built %4
}

define internal fastcc <4 x float> @row_times(%struct.Mat addrspace(2)* %0, <2 x float> %1) unnamed_addr {
  %3 = getelementptr inbounds %struct.Mat, %struct.Mat addrspace(2)* %0, i64 0, i32 0, i64 1
  %4 = load <4 x float>, <4 x float> addrspace(2)* %3, align 16
  %5 = extractelement <2 x float> %1, i64 0
  %6 = insertelement <4 x float> undef, float %5, i64 0
  %7 = shufflevector <4 x float> %6, <4 x float> poison, <4 x i32> zeroinitializer
  %8 = fmul <4 x float> %4, %7
  ret <4 x float> %8
}

define void @built_kernel(i8 addrspace(2)* %buffer0, <2 x i32> %builtin0, %struct._texture_2d_t addrspace(1)* %texture0) local_unnamed_addr {
entry:
  %0 = getelementptr i8, i8 addrspace(2)* %buffer0, i64 112
  %1 = bitcast i8 addrspace(2)* %0 to %struct.Mat addrspace(2)*
  %2 = call <2 x float> @air.convert.f.v2f32.u.v2i32(<2 x i32> %builtin0)
  %3 = call fastcc %struct.Built @built_of(%struct.Mat addrspace(2)* %1, <2 x float> %2)
  %4 = extractvalue %struct.Built %3, 0
  %5 = extractvalue %struct.Built %3, 1
  %6 = call fastcc <4 x float> @row_times(%struct.Mat addrspace(2)* %4, <2 x float> %5)
  %7 = getelementptr i8, i8 addrspace(2)* %buffer0, i64 176
  %8 = bitcast i8 addrspace(2)* %7 to float addrspace(2)*
  %9 = load float, float addrspace(2)* %8, align 4
  %10 = bitcast i8 addrspace(2)* %buffer0 to <4 x float> addrspace(2)*
  %11 = load <4 x float>, <4 x float> addrspace(2)* %10, align 16
  %12 = insertelement <4 x float> undef, float %9, i64 0
  %13 = shufflevector <4 x float> %12, <4 x float> poison, <4 x i32> zeroinitializer
  %14 = fmul <4 x float> %6, %13
  %15 = fadd <4 x float> %14, %11
  call void @air.write_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture %texture0, <2 x i32> %builtin0, <4 x float> %15, i32 0, i32 2)
  ret void
}

declare <2 x float> @air.convert.f.v2f32.u.v2i32(<2 x i32>)
declare void @air.write_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture, <2 x i32>, <4 x float>, i32, i32)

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
!8 = !{void (i8 addrspace(2)*, <2 x i32>, %struct._texture_2d_t addrspace(1)*)* @built_kernel, !9, !10}
!9 = !{}
!10 = !{!11, !12, !13}
!11 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"void"}
!12 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2"}
!13 = !{i32 2, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, write>"}
"#;

    #[test]
    fn a_pointer_returned_inside_a_struct_is_followed() {
        let spv = crate::translate_native_no_retry_constructed_with_options(
            IR,
            crate::passes::Stage::Kernel,
            crate::passes::TransformOptions::default(),
        )
        .expect("the kernel translates");
        let text = crate::disassemble(&spv).unwrap_or_default();
        // the row is read as the buffer's words (four loads of them), never as a float4 through a pointer to a word
        assert!(text.contains("OpLoad"), "{text}");
    }

    #[test]
    fn only_a_struct_with_a_data_pointer_is_that_shape() {
        assert!(super::inline::inline_struct_returned_pointers(IR).is_some());
        // the same module with the pointer given to the function directly: nothing to inline for
        let direct = IR
            .replace("%struct.Built = type { %struct.Mat addrspace(2)*, <2 x float> }", "%struct.Built = type { <2 x float>, <2 x float> }")
            .replace("define internal fastcc %struct.Built @built_of(%struct.Mat addrspace(2)* %0, <2 x float> %1) unnamed_addr {\n  %3 = insertvalue %struct.Built poison, %struct.Mat addrspace(2)* %0, 0\n  %4 = insertvalue %struct.Built %3, <2 x float> %1, 1",
                     "define internal fastcc %struct.Built @built_of(%struct.Mat addrspace(2)* %0, <2 x float> %1) unnamed_addr {\n  %3 = insertvalue %struct.Built poison, <2 x float> %1, 0\n  %4 = insertvalue %struct.Built %3, <2 x float> %1, 1");
        assert_ne!(direct, IR);
        assert!(super::inline::inline_struct_returned_pointers(&direct).is_none());
        // a struct that wraps a texture is one of Metal's handles, not a pointer to data
        let handle = "%struct._texture_2d_t = type opaque\n%\"struct.metal::texture2d\" = type { %struct._texture_2d_t addrspace(1)* }\n\n\
                      define internal fastcc %\"struct.metal::texture2d\" @same(%struct._texture_2d_t addrspace(1)* %0) {\n  \
                      %2 = insertvalue %\"struct.metal::texture2d\" poison, %struct._texture_2d_t addrspace(1)* %0, 0\n  \
                      ret %\"struct.metal::texture2d\" %2\n}\n\n\
                      define void @k(%struct._texture_2d_t addrspace(1)* %t) {\n  \
                      %1 = call fastcc %\"struct.metal::texture2d\" @same(%struct._texture_2d_t addrspace(1)* %t)\n  ret void\n}\n";
        assert!(super::inline::inline_struct_returned_pointers(handle).is_none());
    }
}

// ArcXe (2026-11-15): a pointer into threadgroup memory that a loop steps (emitter/body/gep_provenance.rs, where the
// workgroup lowerings are called). The kernel is the shape of Metal Performance Shaders' histogram kernel, written for
// this test: three rounds, each adding to `p[round]` and then stepping `p` on by 256 elements.
#[cfg(test)]
mod stepped_threadgroup_pointer_tests {
    use crate::fxhash::HashMap;

    const IR: &str = r#"target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"

%"struct.metal::_atomic" = type { i32 }

define void @walk_kernel(%"struct.metal::_atomic" addrspace(3)* nocapture noundef "air-buffer-no-alias" %0, i32 addrspace(1)* nocapture noundef "air-buffer-no-alias" %1, i16 noundef %2) local_unnamed_addr {
  br label %4

4:
  %5 = phi i16 [ 0, %3 ], [ %12, %4 ]
  %6 = phi %"struct.metal::_atomic" addrspace(3)* [ %0, %3 ], [ %11, %4 ]
  %7 = zext i16 %5 to i64
  %8 = getelementptr inbounds %"struct.metal::_atomic", %"struct.metal::_atomic" addrspace(3)* %6, i64 %7, i32 0
  %9 = zext i16 %2 to i32
  %10 = tail call i32 @air.atomic.local.add.u.i32(i32 addrspace(3)* nocapture %8, i32 %9, i32 0, i32 1, i1 true)
  %11 = getelementptr inbounds %"struct.metal::_atomic", %"struct.metal::_atomic" addrspace(3)* %6, i64 256
  %12 = add nuw nsw i16 %5, 1
  %13 = icmp eq i16 %12, 3
  br i1 %13, label %14, label %4

14:
  %15 = getelementptr inbounds %"struct.metal::_atomic", %"struct.metal::_atomic" addrspace(3)* %0, i64 514, i32 0
  %16 = tail call i32 @air.atomic.local.load.i32(i32 addrspace(3)* nocapture %15, i32 0, i32 1, i1 true)
  %17 = zext i16 %2 to i64
  %18 = getelementptr inbounds i32, i32 addrspace(1)* %1, i64 %17
  store i32 %16, i32 addrspace(1)* %18, align 4
  ret void
}

declare i32 @air.atomic.local.add.u.i32(i32 addrspace(3)* nocapture, i32, i32, i32, i1) local_unnamed_addr
declare i32 @air.atomic.local.load.i32(i32 addrspace(3)* nocapture, i32, i32, i1) local_unnamed_addr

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
!8 = !{void (%"struct.metal::_atomic" addrspace(3)*, i32 addrspace(1)*, i16)* @walk_kernel, !9, !10}
!9 = !{}
!10 = !{!11, !13, !14}
!11 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.struct_type_info", !12, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"metal::_atomic", !"air.arg_name", !"local"}
!12 = !{i32 0, i32 4, i32 0, !"uint", !"__s"}
!13 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!14 = !{i32 2, !"air.thread_index_in_threadgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"lid"}
"#;

    #[test]
    fn a_stepped_threadgroup_pointer_counts_each_step_once() {
        let spv = crate::translate_native_no_retry_constructed_with_options(
            IR,
            crate::passes::Stage::Kernel,
            crate::passes::TransformOptions::default(),
        )
        .expect("the kernel translates");
        let text = crate::disassemble(&spv).unwrap_or_default();
        // the 64-bit sums and copies the loop's three rounds are made of, worked out from the module's constants
        let lines: Vec<Vec<&str>> = text.lines().map(|line| line.split_whitespace().collect()).collect();
        let ulong = lines
            .iter()
            .find_map(|words| match words.as_slice() {
                [id, "=", "OpTypeInt", "64", "0"] => Some(*id),
                _ => None,
            })
            .expect("the module has 64-bit integers");
        let mut values: HashMap<&str, u64> = HashMap::default();
        let mut steps = Vec::new();
        for words in &lines {
            match words.as_slice() {
                [result, "=", "OpConstant", ty, number] if *ty == ulong => {
                    if let Ok(number) = number.parse::<u64>() {
                        values.insert(*result, number);
                    }
                }
                [result, "=", "OpIAdd", ty, a, b] if *ty == ulong => {
                    if let (Some(a), Some(b)) = (values.get(a).copied(), values.get(b).copied()) {
                        values.insert(*result, a + b);
                    }
                }
                [result, "=", "OpCopyObject", ty, a] if *ty == ulong => {
                    if let Some(a) = values.get(a).copied() {
                        values.insert(*result, a);
                        steps.push(a);
                    }
                }
                _ => {}
            }
        }
        // (it went 256, 768, 1792: the pointer's own place was added to each step a second time)
        assert_eq!(steps, [256, 512, 768], "where the pointer stands after each round:\n{text}");
    }
}

// ArcXe (2026-11-15, stage 16): memory read through a pointer the emitter gave a placeholder. The kernel is this project's
// own (testdata/arcxe_product_by_row_bytes4.metal, compiled by Apple's compiler into the .ll beside it): a matrix
// product whose matrices are addressed by the bytes a row takes, four floats at a time, as Metal Performance
// Shaders' matrix multiplication does. Its ordinary emission gave five float4 loads a zero each, in a module that
// spirv-val accepts.
#[cfg(test)]
mod placeholder_read_tests {
    use super::*;

    const IR: &str = include_str!("../testdata/arcxe_product_by_row_bytes4.ll");

    fn normalized() -> (String, Option<meta::KernMeta>, Option<String>, bool) {
        let kern = meta::parse_air_kernel_meta(IR);
        let entry = meta::entry_name(IR, "kernel");
        let lowered = crate::native::lower_air_text(IR);
        let merged = vec_scalar_merge::lower_vector_scalar_pointer_merge(&lowered);
        let consumers = inline::inline_pointer_select_consumers(&merged, entry.as_deref());
        (consumers.source, kern, entry, consumers.requires_relooper)
    }

    #[test]
    fn the_ordinary_emission_is_refused_and_names_the_reads() {
        let (source, kern, entry, relooper) = normalized();
        let failure = emit_normalized_air_text(
            source,
            false,
            kern.as_ref(),
            entry.as_deref(),
            None,
            relooper,
            false,
        )
        .err()
        .expect("a kernel that reads memory behind placeholders is not emitted with zeroes");
        assert!(
            failure.error.starts_with(PLACEHOLDER_ACCESS_ERROR),
            "{}",
            failure.error
        );
        assert!(
            failure.error.contains("5 access(es)") && failure.error.contains("a load through"),
            "{}",
            failure.error
        );
    }

    #[test]
    fn the_kernel_is_built_on_device_addresses_and_its_reads_are_loads() {
        let (source, kern, entry, relooper) = normalized();
        assert!(kernel_needs_forced_device_addresses(
            &source,
            false,
            kern.as_ref(),
            entry.as_deref(),
            relooper
        ));
        let spv = crate::translate_native_no_retry_constructed_with_options(
            IR,
            crate::passes::Stage::Kernel,
            crate::passes::TransformOptions::default(),
        )
        .expect("the kernel translates");
        let text = crate::disassemble(&spv).unwrap_or_default();
        let lines: Vec<Vec<&str>> = text
            .lines()
            .map(|line| line.split_whitespace().collect())
            .collect();
        assert!(
            lines
                .iter()
                .any(|words| words.as_slice() == ["OpMemoryModel", "PhysicalStorageBuffer64", "GLSL450"]),
            "the module addresses its buffers by device address:\n{text}"
        );
        let float = lines
            .iter()
            .find_map(|words| match words.as_slice() {
                [id, "=", "OpTypeFloat", "32"] => Some(*id),
                _ => None,
            })
            .expect("the module has floats");
        let float4 = lines
            .iter()
            .find_map(|words| match words.as_slice() {
                [id, "=", "OpTypeVector", element, "4"] if *element == float => Some(*id),
                _ => None,
            })
            .expect("the module has float4");
        let nulls: Vec<&str> = lines
            .iter()
            .filter_map(|words| match words.as_slice() {
                [id, "=", "OpConstantNull", _] => Some(*id),
                _ => None,
            })
            .collect();
        let zero_reads = lines
            .iter()
            .filter(|words| match words.as_slice() {
                [_, "=", "OpCopyObject", ty, value] => *ty == float4 && nulls.contains(value),
                _ => false,
            })
            .count();
        assert_eq!(zero_reads, 0, "no float4 the kernel reads is a zero:\n{text}");
        // b0 to b3, a's four floats and the remainder's row of b are read from the buffers: each is a call of
        // the module's function that loads a float4 at a device address
        let reader = lines
            .windows(2)
            .find_map(|pair| match (pair[0].as_slice(), pair[1].as_slice()) {
                ([pointer, "=", "OpConvertUToPtr", ..], [_, "=", "OpLoad", ty, from, ..])
                    if *ty == float4 && from == pointer =>
                {
                    Some(())
                }
                _ => None,
            });
        assert!(reader.is_some(), "a float4 is loaded at a device address:\n{text}");
        let float4_reads = lines
            .iter()
            .filter(|words| {
                matches!(words.as_slice(), [_, "=", "OpFunctionCall", ty, ..] if *ty == float4)
            })
            .count();
        assert_eq!(float4_reads, 6, "the kernel's six float4 reads:\n{text}");
    }

    #[test]
    fn the_reflection_names_the_address_table_the_module_reads() {
        let reflection = crate::reflect_sanitized(
            IR,
            crate::passes::Stage::Kernel,
            crate::passes::TransformOptions::default(),
        )
        .expect("the kernel is reflected");
        assert!(
            reflection
                .bindings
                .iter()
                .any(|binding| binding.kind == crate::reflect::ResourceKind::BufferAddressTable),
            "{:?}",
            reflection
                .bindings
                .iter()
                .map(|binding| binding.kind)
                .collect::<Vec<_>>()
        );
    }

    #[test]
    fn only_a_module_that_merges_pointers_is_asked() {
        assert!(module_has_pointer_merges(
            "  %p = phi float addrspace(1)* [ %a, %x ], [ %b, %y ]\n"
        ));
        assert!(module_has_pointer_merges(
            "  %p = phi ptr addrspace(1) [ %a, %x ], [ %b, %y ]\n"
        ));
        assert!(module_has_pointer_merges(
            "  %p = select i1 %c, i8 addrspace(1)* %a, i8 addrspace(1)* %b\n"
        ));
        assert!(module_has_pointer_merges(
            "  %p = select i1 %c, ptr %a, ptr %b\n"
        ));
        assert!(module_has_pointer_merges(
            "  %p = inttoptr i64 %a to float addrspace(1)*\n"
        ));
        assert!(module_has_pointer_merges(
            "  %p = load float addrspace(1)*, float addrspace(1)* addrspace(1)* %a, align 8\n"
        ));
        assert!(module_has_pointer_merges(
            "  %p = load ptr addrspace(2), ptr addrspace(1) %a\n"
        ));
        assert!(!module_has_pointer_merges(
            "  %v = phi <4 x float> [ zeroinitializer, %x ], [ %w, %y ]\n  %s = select i1 %c, float %a, float %b\n  \
             %q = getelementptr inbounds float, float addrspace(1)* %a, i64 %i\n  store float* %q, float** %r\n  \
             %f = load float, float addrspace(1)* %q, align 4\n  %g = load <4 x float>, ptr addrspace(1) %q\n"
        ));
        // and a kernel without any is answered without an emission
        assert!(!kernel_needs_forced_device_addresses(
            "define void @k(float addrspace(1)* %a) {\n  %v = load float, float addrspace(1)* %a\n  ret void\n}\n",
            false,
            None,
            Some("k"),
            false
        ));
    }
}
