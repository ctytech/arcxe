//! ArcXe (2026-11-30): a pointer that walks a buffer becomes an index into the buffer.
//!
//! Found with every program on the card: SwiftUI's renderer (RenderBox, `default.metallib`) draws a path with
//! vertex functions that look a segment up in a buffer by bisection, and Apple's compiler keeps the place it has
//! reached as a POINTER that a loop moves:
//!
//! ```text
//! 74:
//!   %75 = phi %Seg addrspace(1)* [ %85, %74 ], [ %65, %62 ]        ; %65 = getelementptr %Seg, %Seg addrspace(1)* %6, i64 1
//!   %79 = getelementptr inbounds %Seg, %Seg addrspace(1)* %75, i64 %78
//!   %80 = getelementptr inbounds %Seg, %Seg addrspace(1)* %79, i64 0, i32 0
//!   %81 = load i32, i32 addrspace(1)* %80, align 4
//!   %85 = select i1 %82, %Seg addrspace(1)* %75, %Seg addrspace(1)* %79
//! ```
//!
//! SPIR-V's logical addressing has no pointer that is one of two places, let alone one a loop steps: the emitter
//! leaves such a pointer a placeholder and refuses the function ("memory behind a placeholder: 11 access(es)
//! through an unmodeled pointer placeholder"), and with the helpers inlined it built an access chain with the
//! choice where a struct's member number belongs. `path_interior_vertex`, `path_exterior_vertex`,
//! `path_edges_vertex` and `path_distance_vertex` were refused so, and every SwiftUI program drew its shapes with
//! pipeline states that draw nothing.
//!
//! Every pointer of such a family is the same buffer argument stepped by a whole number of elements. So the
//! family is rewritten, in the text, to carry that number:
//!
//! ```text
//! 74:
//!   %75.bcur = phi i64 [ %85.bcur, %74 ], [ %65.bcur, %62 ]         ; %65.bcur = add i64 0, 1
//!   %79.bcur = add i64 %75.bcur, %78
//!   %80 = getelementptr inbounds %Seg, %Seg addrspace(1)* %6, i64 %79.bcur, i32 0
//!   %81 = load i32, i32 addrspace(1)* %80, align 4
//!   %85.bcur = select i1 %82, i64 %75.bcur, i64 %79.bcur
//! ```
//!
//! and an access through a member is the buffer argument indexed by the member's number, which is the form a
//! function has that indexes the buffer itself (`buffer[i].field`).
//!
//! The same renderer's gradients keep their stops in a buffer the function knows as `void *` (or in a union in
//! a constant buffer) and walk it by BYTES, through casts:
//!
//! ```text
//!   %14 = phi %Stop addrspace(1)* [ %6, %10 ], [ %30, %12 ]         ; %6 = bitcast i8 addrspace(1)* %1 to %Stop addrspace(1)*
//!   %17 = bitcast %Stop addrspace(1)* %14 to i8 addrspace(1)*
//!   %20 = getelementptr inbounds i8, i8 addrspace(1)* %17, i64 %19  ; a number of stops times a stride that is 16 or 36
//!   %21 = bitcast i8 addrspace(1)* %20 to half addrspace(1)*
//!   %22 = load half, half addrspace(1)* %21, align 2
//!   %28 = bitcast i8 addrspace(1)* %20 to %Stop addrspace(1)*
//!   %30 = select i1 %27, %Stop addrspace(1)* %28, %Stop addrspace(1)* %14
//! ```
//!
//! (`primitive_gradient_fragment` and its kind: "memory behind a placeholder: 12 access(es)" in the icon service.)
//! Such a family has no one element type to count in, so it carries the number of BYTES from the argument: a
//! cast keeps it, a getelementptr adds its own offset to it (the sizes and the places of members are worked out
//! from the module's types, by LLVM's rules and the data layout Metal's compiler states), and whatever reads or
//! writes through a member is handed the argument as bytes, stepped by that number and cast to the member's type:
//!
//! ```text
//!   %14.bcur = phi i64 [ 0, %10 ], [ %30.bcur, %12 ]
//!   %20.bcur.m = mul i64 %19, 1
//!   %20.bcur = add i64 %14.bcur, %20.bcur.m
//!   %21.bcur.p1 = getelementptr inbounds i8, i8 addrspace(1)* %1, i64 %20.bcur
//!   %21.bcur.q1 = bitcast i8 addrspace(1)* %21.bcur.p1 to half addrspace(1)*
//!   %22 = load half, half addrspace(1)* %21.bcur.q1, align 2
//!   %30.bcur = select i1 %27, i64 %20.bcur, i64 %14.bcur
//! ```
//!
//! which is how a function reads that addresses the buffer by bytes itself, and that the emitter takes.
//!
//! Deliberately narrow. Vertex and fragment functions only: a kernel with such pointers is built on its
//! buffers' addresses, as before. Typed pointers only (what Apple's libraries are compiled to). A family is the pointer
//! phis and selects of one pointer type in address space 1 or 2 (a buffer argument's), the one-index
//! getelementptrs between them and those that step a member on; all of it must lead back to ONE value, and that
//! value must be an argument of the function, which is there everywhere. A family that reaches anything else (a
//! loaded pointer, a call's result, `null`, two arguments) is left as it was, for the emitter to accept or refuse
//! as before. A family with casts or steps of other types in it is counted in bytes (the second form above), if
//! every size it needs can be worked out; one that is of one type throughout is counted in elements.

use super::lex::{instruction_without_attachments, split_top_level};
use crate::fxhash::HashMap;
use std::borrow::Cow;

const SUFFIX: &str = ".bcur";

fn is_plain_local(name: &str) -> bool {
    name.len() > 1
        && name.starts_with('%')
        && name[1..].chars().all(|c| c.is_ascii_alphanumeric() || matches!(c, '.' | '_' | '-' | '$'))
}

/// Is `ty` a pointer into a buffer argument's memory: `<pointee> addrspace(1)*` or `addrspace(2)*`? The pointee.
fn buffer_pointee(ty: &str) -> Option<&str> {
    let pointee = ty.strip_suffix(" addrspace(1)*").or_else(|| ty.strip_suffix(" addrspace(2)*"))?;
    // (a pointer to a pointer is another matter: its elements are not what the buffer holds)
    if pointee.is_empty() || pointee.ends_with('*') {
        return None;
    }
    Some(pointee)
}

/// `<ty> <value>` -> (ty, value), for a type that ends in `*`.
fn typed_pointer(text: &str) -> Option<(&str, &str)> {
    let at = text.rfind("* ")?;
    let (ty, value) = (text[..=at].trim(), text[at + 2..].trim());
    if value.is_empty() || value.contains(char::is_whitespace) {
        return None;
    }
    Some((ty, value))
}

/// `<int type> <value>` of a getelementptr index -> (bits, value)
fn typed_index(text: &str) -> Option<(u32, &str)> {
    let (ty, value) = text.split_once(' ')?;
    let bits: u32 = ty.strip_prefix('i')?.parse().ok()?;
    let value = value.trim();
    if !(bits == 32 || bits == 64) || value.is_empty() || value.contains(char::is_whitespace) {
        return None;
    }
    if !is_plain_local(value) && value.parse::<i64>().is_err() {
        return None;
    }
    Some((bits, value))
}

#[derive(Clone, Debug)]
enum Def {
    /// `phi <ty> [ v, %label ], ...`: (value, label) pairs
    Phi(Vec<(String, String)>),
    /// `select i1 c, <ty> a, <ty> b`
    Select(String, String, String),
    /// `getelementptr [inbounds] T, <ty> p, iN idx`: (p, bits of the index, idx)
    Step(String, u32, String),
}

#[derive(Clone, Debug)]
struct Candidate {
    line: usize,
    ty: String,
    def: Def,
}

impl Candidate {
    /// The pointers this one is made of.
    fn sources(&self) -> Vec<&str> {
        match &self.def {
            Def::Phi(incoming) => incoming.iter().map(|(value, _)| value.as_str()).collect(),
            Def::Select(_, a, b) => vec![a.as_str(), b.as_str()],
            Def::Step(p, _, _) => vec![p.as_str()],
        }
    }
}

/// `  %name = <rest>` -> (name, rest), attachments and comment taken off.
fn assignment(line: &str) -> Option<(&str, &str)> {
    let (name, rest) = instruction_without_attachments(line).trim().split_once(" = ")?;
    if !is_plain_local(name) {
        return None;
    }
    Some((name, rest.trim()))
}

fn candidate(index: usize, line: &str) -> Option<(String, Candidate)> {
    let (name, rest) = assignment(line)?;
    if let Some(phi) = rest.strip_prefix("phi ") {
        let open = phi.find(" [")?;
        let ty = phi[..open].trim();
        buffer_pointee(ty)?;
        let mut incoming = Vec::new();
        for pair in split_top_level(&phi[open..], ',') {
            let inner = pair.strip_prefix('[')?.strip_suffix(']')?;
            let (value, label) = inner.split_once(',')?;
            incoming.push((value.trim().to_string(), label.trim().to_string()));
        }
        if incoming.is_empty() {
            return None;
        }
        return Some((name.to_string(), Candidate { line: index, ty: ty.to_string(), def: Def::Phi(incoming) }));
    }
    if let Some(select) = rest.strip_prefix("select i1 ") {
        let parts = split_top_level(select, ',');
        if parts.len() != 3 {
            return None;
        }
        let (ty, a) = typed_pointer(parts[1])?;
        let (ty_b, b) = typed_pointer(parts[2])?;
        buffer_pointee(ty)?;
        if ty != ty_b {
            return None;
        }
        let def = Def::Select(parts[0].to_string(), a.to_string(), b.to_string());
        return Some((name.to_string(), Candidate { line: index, ty: ty.to_string(), def }));
    }
    if let Some(gep) = rest.strip_prefix("getelementptr ") {
        let gep = gep.strip_prefix("inbounds ").unwrap_or(gep);
        let parts = split_top_level(gep, ',');
        if parts.len() != 3 {
            return None;
        }
        let (ty, p) = typed_pointer(parts[1])?;
        if buffer_pointee(ty)? != parts[0] {
            return None;
        }
        let (bits, idx) = typed_index(parts[2])?;
        let def = Def::Step(p.to_string(), bits, idx.to_string());
        return Some((name.to_string(), Candidate { line: index, ty: ty.to_string(), def }));
    }
    None
}

/// The names of the function's arguments, from its `define` line.
fn arguments(define: &str) -> Vec<&str> {
    let Some(open) = define.find('(') else { return Vec::new() };
    let Some(close) = super::lex::matching_paren(define, open) else { return Vec::new() };
    split_top_level(&define[open + 1..close], ',')
        .into_iter()
        .filter_map(|argument| argument.rsplit(char::is_whitespace).next())
        .filter(|name| is_plain_local(name))
        .collect()
}

/// Every place in `line` where the local `name` stands as a whole name.
fn occurrences(line: &str, name: &str) -> Vec<usize> {
    let mut found = Vec::new();
    let mut from = 0;
    while let Some(at) = line[from..].find(name) {
        let start = from + at;
        let end = start + name.len();
        let before_ok = start == 0 || !matches!(line.as_bytes()[start - 1], b'%' | b'@' | b'!');
        let after_ok = line[end..]
            .chars()
            .next()
            .map_or(true, |c| !(c.is_ascii_alphanumeric() || matches!(c, '.' | '_' | '-' | '$' | '"')));
        if before_ok && after_ok {
            found.push(start);
        }
        from = end;
    }
    found
}

fn replace_name(line: &str, name: &str, with: &str) -> String {
    let mut out = String::with_capacity(line.len() + 16);
    let mut last = 0;
    for at in occurrences(line, name) {
        out.push_str(&line[last..at]);
        out.push_str(with);
        last = at + name.len();
    }
    out.push_str(&line[last..]);
    out
}

/// What a member's number is called (or is, for the argument itself and for what is undefined).
fn cursor(value: &str, base: &str, members: &HashMap<String, Candidate>) -> Option<String> {
    if value == base {
        return Some("0".to_string());
    }
    if value == "undef" || value == "poison" {
        return Some(value.to_string());
    }
    members.contains_key(value).then(|| format!("{value}{SUFFIX}"))
}

fn lower_function(body: &mut Vec<String>) -> usize {
    if body.is_empty() {
        return 0;
    }
    let arguments: Vec<String> = arguments(&body[0]).into_iter().map(str::to_string).collect();
    let mut candidates: HashMap<String, Candidate> = HashMap::default();
    for (index, line) in body.iter().enumerate().skip(1) {
        if let Some((name, found)) = candidate(index, line) {
            candidates.insert(name, found);
        }
    }
    if !candidates.values().any(|c| !matches!(c.def, Def::Step(..))) {
        return 0;
    }
    // The families: a phi or a select and what it is made of, as far as that is phis, selects and steps; then
    // the steps that go on from a member. Each family has one root, kept by union-find over the names.
    let mut family: HashMap<String, String> = HashMap::default();
    fn root(family: &mut HashMap<String, String>, name: &str) -> String {
        let mut at = name.to_string();
        while let Some(parent) = family.get(&at) {
            if *parent == at {
                break;
            }
            at = parent.clone();
        }
        family.insert(name.to_string(), at.clone());
        at
    }
    let mut pending: Vec<String> =
        candidates.iter().filter(|(_, c)| !matches!(c.def, Def::Step(..))).map(|(name, _)| name.clone()).collect();
    pending.sort();
    for name in &pending {
        family.entry(name.clone()).or_insert_with(|| name.clone());
    }
    while let Some(name) = pending.pop() {
        let sources: Vec<String> = candidates[&name].sources().into_iter().map(str::to_string).collect();
        for source in sources {
            if !candidates.contains_key(&source) {
                continue;
            }
            if !family.contains_key(&source) {
                family.insert(source.clone(), source.clone());
                pending.push(source.clone());
            }
            let (a, b) = (root(&mut family, &name), root(&mut family, &source));
            if a != b {
                family.insert(a, b);
            }
        }
    }
    loop {
        let mut grown = false;
        let mut names: Vec<&String> = candidates.keys().collect();
        names.sort();
        for name in names {
            if family.contains_key(name) {
                continue;
            }
            if let Def::Step(p, _, _) = &candidates[name].def {
                if family.contains_key(p) {
                    let parent = root(&mut family, p);
                    family.insert(name.clone(), parent);
                    grown = true;
                }
            }
        }
        if !grown {
            break;
        }
    }
    // Each family's type and what it leads back to.
    struct Family {
        ty: String,
        base: Option<String>,
        good: bool,
        members: Vec<String>,
    }
    let mut families: HashMap<String, Family> = HashMap::default();
    let mut names: Vec<String> = family.keys().cloned().collect();
    names.sort();
    for name in &names {
        let top = root(&mut family, name);
        let found = &candidates[name];
        let entry = families
            .entry(top)
            .or_insert_with(|| Family { ty: found.ty.clone(), base: None, good: true, members: Vec::new() });
        entry.members.push(name.clone());
        if entry.ty != found.ty {
            entry.good = false;
        }
        for source in found.sources() {
            if candidates.contains_key(source) && family.contains_key(source) {
                continue;
            }
            if source == "undef" || source == "poison" {
                continue;
            }
            match &entry.base {
                None if arguments.iter().any(|argument| argument == source) => entry.base = Some(source.to_string()),
                Some(base) if base == source => {}
                _ => entry.good = false,
            }
        }
    }
    let mut lowered = 0;
    let mut tops: Vec<String> = families.keys().cloned().collect();
    tops.sort();
    // (line -> its replacement and what goes before it)
    let mut replaced: HashMap<usize, String> = HashMap::default();
    let mut before: HashMap<usize, Vec<String>> = HashMap::default();
    let mut member_base: HashMap<String, (String, String)> = HashMap::default();
    let mut all_members: HashMap<String, Candidate> = HashMap::default();
    for top in &tops {
        let found = &families[top];
        let Some(base) = &found.base else { continue };
        if !found.good || !found.members.iter().any(|name| !matches!(candidates[name].def, Def::Step(..))) {
            continue;
        }
        if found.members.iter().any(|name| body.iter().any(|line| line.contains(&format!("{name}{SUFFIX}")))) {
            continue;
        }
        for name in &found.members {
            member_base.insert(name.clone(), (base.clone(), found.ty.clone()));
            all_members.insert(name.clone(), candidates[name].clone());
        }
    }
    if all_members.is_empty() {
        return 0;
    }
    // The members themselves: the same instruction, of numbers.
    let mut ok = true;
    for (name, found) in &all_members {
        let (base, _) = &member_base[name];
        let indent = "  ";
        let line = match &found.def {
            Def::Phi(incoming) => {
                let mut pairs = Vec::new();
                for (value, label) in incoming {
                    match cursor(value, base, &all_members) {
                        Some(number) => pairs.push(format!("[ {number}, {label} ]")),
                        None => ok = false,
                    }
                }
                format!("{indent}{name}{SUFFIX} = phi i64 {}", pairs.join(", "))
            }
            Def::Select(condition, a, b) => match (cursor(a, base, &all_members), cursor(b, base, &all_members)) {
                (Some(a), Some(b)) => format!("{indent}{name}{SUFFIX} = select i1 {condition}, i64 {a}, i64 {b}"),
                _ => {
                    ok = false;
                    String::new()
                }
            },
            Def::Step(p, bits, idx) => match cursor(p, base, &all_members) {
                Some(from) => {
                    let step = if *bits == 64 || !is_plain_local(idx) {
                        idx.clone()
                    } else {
                        before
                            .entry(found.line)
                            .or_default()
                            .push(format!("{indent}{name}{SUFFIX}.w = sext i32 {idx} to i64"));
                        format!("{name}{SUFFIX}.w")
                    };
                    format!("{indent}{name}{SUFFIX} = add i64 {from}, {step}")
                }
                None => {
                    ok = false;
                    String::new()
                }
            },
        };
        replaced.insert(found.line, line);
    }
    if !ok {
        return 0;
    }
    // What uses a member: a getelementptr from it indexes the argument by the member's number plus its own first
    // index; anything else is handed the argument's element of that number.
    let mut made = 0usize;
    let mut member_names: Vec<&String> = all_members.keys().collect();
    member_names.sort();
    for index in 1..body.len() {
        if replaced.contains_key(&index) {
            continue;
        }
        let mut line = body[index].clone();
        if !member_names.iter().any(|name| !occurrences(&line, name).is_empty()) {
            continue;
        }
        // a phi of another kind cannot have something put before it; no member is used by one (a pointer phi of
        // the member's type would be a member)
        if assignment(&line).is_some_and(|(_, rest)| rest.starts_with("phi ")) {
            return 0;
        }
        let mut prologue = Vec::new();
        for name in &member_names {
            if occurrences(&line, name).is_empty() {
                continue;
            }
            let (base, ty) = &member_base[*name];
            let pointee = buffer_pointee(ty).unwrap_or_default();
            let number = format!("{name}{SUFFIX}");
            // getelementptr [inbounds] T, <ty> %member, iN first, ...
            let from_member = format!("{pointee}, {ty} {name}, ");
            if let (Some((_, rest)), Some(at)) = (assignment(&line), line.find(&from_member)) {
                if rest.starts_with("getelementptr ") && occurrences(&line, name).len() == 1 {
                    let tail = &line[at + from_member.len()..];
                    let first_end = tail.find(',').unwrap_or(tail.len());
                    if let Some((bits, first)) = typed_index(tail[..first_end].trim()) {
                        let index_value = if first == "0" {
                            number.clone()
                        } else {
                            made += 1;
                            let step = if bits == 64 || !is_plain_local(first) {
                                first.to_string()
                            } else {
                                prologue.push(format!("  {number}.w{made} = sext i32 {first} to i64"));
                                format!("{number}.w{made}")
                            };
                            prologue.push(format!("  {number}.i{made} = add i64 {number}, {step}"));
                            format!("{number}.i{made}")
                        };
                        line = format!(
                            "{}{pointee}, {ty} {base}, i64 {index_value}{}",
                            &line[..at],
                            &tail[first_end..]
                        );
                        continue;
                    }
                }
            }
            made += 1;
            let place = format!("{number}.p{made}");
            prologue.push(format!("  {place} = getelementptr {pointee}, {ty} {base}, i64 {number}"));
            line = replace_name(&line, name, &place);
        }
        if !prologue.is_empty() {
            before.entry(index).or_default().extend(prologue);
        }
        replaced.insert(index, line);
    }
    let mut out = Vec::with_capacity(body.len() + before.len() * 2);
    for (index, line) in body.iter().enumerate() {
        // (what goes before a phi goes behind the block's phis: the member phis stay in their place, and only a
        // step's widened index is ever put before a member, which no phi is)
        if let Some(lines) = before.get(&index) {
            out.extend(lines.iter().cloned());
        }
        match replaced.get(&index) {
            Some(new) => out.push(new.clone()),
            None => out.push(line.clone()),
        }
    }
    lowered += all_members.len();
    *body = out;
    lowered
}

// --- the byte form ---------------------------------------------------------------------------------------------

/// The module's named types: `%name = type <body>` -> (name, body).
fn named_types(san_ll: &str) -> HashMap<&str, &str> {
    let mut types = HashMap::default();
    for line in san_ll.lines() {
        if line.starts_with("define ") {
            break;
        }
        if !line.starts_with('%') {
            continue;
        }
        if let Some((name, body)) = line.split_once(" = type ") {
            types.insert(name.trim(), body.trim());
        }
    }
    types
}

/// The members of a struct's or an array's body between its outer brackets, by commas at the top level.
fn inner<'a>(ty: &'a str, open: &str, close: &str) -> Option<&'a str> {
    Some(ty.strip_prefix(open)?.strip_suffix(close)?.trim())
}

/// (alloc size, alignment) of a type in bytes, by LLVM's rules for the layout Metal's compiler states
/// ("...-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-..."): a vector is as large and as aligned
/// as the next power of two of its bits. None for what has no size here (opaque, a function, an unknown name).
fn size_align(ty: &str, types: &HashMap<&str, &str>, depth: u32) -> Option<(u64, u64)> {
    let ty = ty.trim();
    if depth > 32 {
        return None;
    }
    if ty.ends_with('*') {
        return Some((8, 8));
    }
    match ty {
        "half" => return Some((2, 2)),
        "float" => return Some((4, 4)),
        "double" => return Some((8, 8)),
        _ => {}
    }
    if let Some(bits) = ty.strip_prefix('i').and_then(|bits| bits.parse::<u64>().ok()) {
        let bytes = bits.div_ceil(8).max(1).next_power_of_two();
        return (bytes <= 8).then_some((bytes, bytes));
    }
    if let Some(body) = inner(ty, "<{", "}>") {
        let mut size = 0;
        if !body.is_empty() {
            for member in split_top_level(body, ',') {
                size += size_align(member, types, depth + 1)?.0;
            }
        }
        return Some((size, 1));
    }
    if let Some(body) = inner(ty, "{", "}") {
        let (mut size, mut align) = (0u64, 1u64);
        if !body.is_empty() {
            for member in split_top_level(body, ',') {
                let (s, a) = size_align(member, types, depth + 1)?;
                size = size.next_multiple_of(a) + s;
                align = align.max(a);
            }
        }
        return Some((size.next_multiple_of(align), align));
    }
    if let Some(body) = inner(ty, "[", "]") {
        let (count, element) = body.split_once(" x ")?;
        let (s, a) = size_align(element, types, depth + 1)?;
        return Some((count.trim().parse::<u64>().ok()?.checked_mul(s)?, a));
    }
    if let Some(body) = inner(ty, "<", ">") {
        let (count, element) = body.split_once(" x ")?;
        let (s, _) = size_align(element, types, depth + 1)?;
        let bytes = count.trim().parse::<u64>().ok()?.checked_mul(s)?.max(1).next_power_of_two();
        return (bytes <= 128).then_some((bytes, bytes));
    }
    if ty.starts_with('%') {
        return size_align(types.get(ty)?, types, depth + 1);
    }
    None
}

/// One step into a type: the offset of what index `at` names, and its type.
fn step_into<'a>(ty: &'a str, at: u64, types: &HashMap<&'a str, &'a str>) -> Option<(u64, &'a str)> {
    let ty = ty.trim();
    if ty.starts_with('%') {
        return step_into(types.get(ty)?, at, types);
    }
    let packed = ty.starts_with("<{");
    if let Some(body) = inner(ty, "<{", "}>").or_else(|| inner(ty, "{", "}")) {
        let mut offset = 0u64;
        for (index, member) in split_top_level(body, ',').into_iter().enumerate() {
            let (s, a) = size_align(member, types, 0)?;
            if !packed {
                offset = offset.next_multiple_of(a);
            }
            if index as u64 == at {
                return Some((offset, member));
            }
            offset += s;
        }
        return None;
    }
    if let Some(body) = inner(ty, "[", "]").or_else(|| inner(ty, "<", ">")) {
        let (_, element) = body.split_once(" x ")?;
        let element = element.trim();
        return Some((at.checked_mul(size_align(element, types, 0)?.0)?, element));
    }
    None
}

#[derive(Clone, Debug)]
enum ByteDef {
    Phi(Vec<(String, String)>),
    Select(String, String, String),
    /// `bitcast <ty> p to <ty>`: the same place
    Cast(String),
    /// a getelementptr from p: bytes that are known, and a first index that is not with the size it steps by
    Gep { from: String, constant: i64, dynamic: Option<(u32, String, u64)> },
}

#[derive(Clone, Debug)]
struct ByteCandidate {
    line: usize,
    ty: String,
    def: ByteDef,
    /// the type the instruction's text gives its source pointer (a leaf's type is learnt from it)
    source_ty: Option<String>,
}

impl ByteCandidate {
    fn sources(&self) -> Vec<&str> {
        match &self.def {
            ByteDef::Phi(incoming) => incoming.iter().map(|(value, _)| value.as_str()).collect(),
            ByteDef::Select(_, a, b) => vec![a.as_str(), b.as_str()],
            ByteDef::Cast(p) => vec![p.as_str()],
            ByteDef::Gep { from, .. } => vec![from.as_str()],
        }
    }
}

fn address_space(ty: &str) -> Option<&str> {
    buffer_pointee(ty)?;
    if ty.ends_with(" addrspace(1)*") {
        Some("addrspace(1)")
    } else {
        Some("addrspace(2)")
    }
}

fn byte_candidate(index: usize, line: &str, types: &HashMap<&str, &str>) -> Option<(String, ByteCandidate)> {
    if let Some((name, found)) = candidate(index, line) {
        // a phi or a select of buffer pointers; a one-index step is taken below with its size
        let def = match found.def {
            Def::Phi(incoming) => Some(ByteDef::Phi(incoming)),
            Def::Select(c, a, b) => Some(ByteDef::Select(c, a, b)),
            Def::Step(..) => None,
        };
        if let Some(def) = def {
            return Some((name, ByteCandidate { line: index, ty: found.ty, def, source_ty: None }));
        }
    }
    let (name, rest) = assignment(line)?;
    if let Some(cast) = rest.strip_prefix("bitcast ") {
        let (from, to) = cast.split_once(" to ")?;
        let (from_ty, p) = typed_pointer(from)?;
        let to = to.trim();
        if address_space(from_ty)? != address_space(to)? || !(is_plain_local(p)) {
            return None;
        }
        let def = ByteDef::Cast(p.to_string());
        return Some((name.to_string(), ByteCandidate { line: index, ty: to.to_string(), def, source_ty: Some(from_ty.to_string()) }));
    }
    let gep = rest.strip_prefix("getelementptr ")?;
    let gep = gep.strip_prefix("inbounds ").unwrap_or(gep);
    let parts = split_top_level(gep, ',');
    if parts.len() < 3 {
        return None;
    }
    let (ty, p) = typed_pointer(parts[1])?;
    let space = address_space(ty)?;
    if buffer_pointee(ty)? != parts[0] || !is_plain_local(p) {
        return None;
    }
    let (bits, first) = typed_index(parts[2])?;
    let element = size_align(parts[0], types, 0)?.0;
    let mut constant: i64 = 0;
    let mut dynamic = None;
    match first.parse::<i64>() {
        Ok(number) => constant = number.checked_mul(i64::try_from(element).ok()?)?,
        Err(_) => dynamic = Some((bits, first.to_string(), element)),
    }
    // the rest of the indices name members and elements by number
    let mut at: &str = parts[0];
    for part in &parts[3..] {
        let (_, value) = typed_index(part)?;
        let (offset, next) = step_into(at, value.parse::<u64>().ok()?, types)?;
        constant = constant.checked_add(i64::try_from(offset).ok()?)?;
        at = next;
    }
    let def = ByteDef::Gep { from: p.to_string(), constant, dynamic };
    Some((name.to_string(), ByteCandidate { line: index, ty: format!("{at} {space}*"), def, source_ty: Some(ty.to_string()) }))
}

fn lower_function_bytes(body: &mut Vec<String>, types: &HashMap<&str, &str>) -> usize {
    if body.is_empty() {
        return 0;
    }
    let arguments: Vec<String> = arguments(&body[0]).into_iter().map(str::to_string).collect();
    let mut candidates: HashMap<String, ByteCandidate> = HashMap::default();
    for (index, line) in body.iter().enumerate().skip(1) {
        if let Some((name, found)) = byte_candidate(index, line, types) {
            candidates.insert(name, found);
        }
    }
    let is_seed = |c: &ByteCandidate| matches!(c.def, ByteDef::Phi(_) | ByteDef::Select(..));
    if !candidates.values().any(is_seed) {
        return 0;
    }
    // the family of every seed: what it is made of, then what steps on from a member
    let mut member: HashMap<String, usize> = HashMap::default();     // name -> family number
    let mut seeds: Vec<String> = candidates.iter().filter(|(_, c)| is_seed(c)).map(|(name, _)| name.clone()).collect();
    seeds.sort();
    let mut families = 0usize;
    let mut merge: Vec<usize> = Vec::new();
    fn top(merge: &[usize], mut at: usize) -> usize {
        while merge[at] != at {
            at = merge[at];
        }
        at
    }
    for seed in &seeds {
        if member.contains_key(seed) {
            continue;
        }
        let family = families;
        families += 1;
        merge.push(family);
        let mut pending = vec![seed.clone()];
        member.insert(seed.clone(), family);
        while let Some(name) = pending.pop() {
            let sources: Vec<String> = candidates[&name].sources().into_iter().map(str::to_string).collect();
            for source in sources {
                if !candidates.contains_key(&source) {
                    continue;
                }
                match member.get(&source) {
                    Some(&other) => {
                        let (a, b) = (top(&merge, family), top(&merge, other));
                        if a != b {
                            merge[a] = b;
                        }
                    }
                    None => {
                        member.insert(source.clone(), family);
                        pending.push(source);
                    }
                }
            }
        }
    }
    loop {
        let mut grown = false;
        let mut names: Vec<&String> = candidates.keys().collect();
        names.sort();
        for name in names {
            if member.contains_key(name) {
                continue;
            }
            let from = match &candidates[name].def {
                ByteDef::Cast(p) => p,
                ByteDef::Gep { from, .. } => from,
                _ => continue,
            };
            if let Some(&family) = member.get(from) {
                member.insert(name.clone(), family);
                grown = true;
            }
        }
        if !grown {
            break;
        }
    }
    // what each family leads back to
    #[derive(Default)]
    struct Family {
        base: Option<(String, String)>,     // the argument and its type
        bad: bool,
        seeded: bool,
        space: Option<String>,
    }
    let mut found: HashMap<usize, Family> = HashMap::default();
    let mut names: Vec<String> = member.keys().cloned().collect();
    names.sort();
    for name in &names {
        let family = found.entry(top(&merge, member[name])).or_default();
        let c = &candidates[name];
        family.seeded |= is_seed(c);
        match (address_space(&c.ty), &family.space) {
            (Some(space), None) => family.space = Some(space.to_string()),
            (Some(space), Some(have)) if have == space => {}
            _ => family.bad = true,
        }
        for source in c.sources() {
            if member.contains_key(source) || source == "undef" || source == "poison" {
                continue;
            }
            // (a leaf: the argument, with the type the instruction that uses it says it has)
            let is_argument = arguments.iter().any(|argument| argument == source);
            match (&family.base, &c.source_ty) {
                (None, Some(ty)) if is_argument => family.base = Some((source.to_string(), ty.clone())),
                (None, None) if is_argument => family.base = Some((source.to_string(), c.ty.clone())),
                (Some((base, _)), _) if base == source => {}
                _ => family.bad = true,
            }
        }
    }
    let good = |name: &str| -> Option<(&Family, usize)> {
        let number = top(&merge, *member.get(name)?);
        let family = found.get(&number)?;
        (!family.bad && family.seeded && family.base.is_some()).then_some((family, number))
    };
    let members: Vec<String> = names.iter().filter(|name| good(name).is_some()).cloned().collect();
    if members.is_empty() || members.iter().any(|name| body.iter().any(|line| line.contains(&format!("{name}{SUFFIX}")))) {
        return 0;
    }
    let number_of = |value: &str, base: &str| -> Option<String> {
        if value == base {
            return Some("0".to_string());
        }
        if value == "undef" || value == "poison" {
            return Some(value.to_string());
        }
        members.iter().any(|name| name == value).then(|| format!("{value}{SUFFIX}"))
    };
    let mut replaced: HashMap<usize, Vec<String>> = HashMap::default();
    for name in &members {
        let (family, _) = good(name).unwrap();
        let base = &family.base.as_ref().unwrap().0;
        let c = &candidates[name];
        let mut lines = Vec::new();
        match &c.def {
            ByteDef::Phi(incoming) => {
                let mut pairs = Vec::new();
                for (value, label) in incoming {
                    pairs.push(format!("[ {}, {label} ]", match number_of(value, base) { Some(number) => number, None => return 0 }));
                }
                lines.push(format!("  {name}{SUFFIX} = phi i64 {}", pairs.join(", ")));
            }
            ByteDef::Select(condition, a, b) => {
                let (a, b) = (match number_of(a, base) { Some(number) => number, None => return 0 }, match number_of(b, base) { Some(number) => number, None => return 0 });
                lines.push(format!("  {name}{SUFFIX} = select i1 {condition}, i64 {a}, i64 {b}"));
            }
            ByteDef::Cast(p) => {
                lines.push(format!("  {name}{SUFFIX} = add i64 {}, 0", match number_of(p, base) { Some(number) => number, None => return 0 }));
            }
            ByteDef::Gep { from, constant, dynamic } => {
                let from = match number_of(from, base) { Some(number) => number, None => return 0 };
                match dynamic {
                    None => lines.push(format!("  {name}{SUFFIX} = add i64 {from}, {constant}")),
                    Some((bits, index, size)) => {
                        let wide = if *bits == 64 {
                            index.clone()
                        } else {
                            lines.push(format!("  {name}{SUFFIX}.w = sext i32 {index} to i64"));
                            format!("{name}{SUFFIX}.w")
                        };
                        lines.push(format!("  {name}{SUFFIX}.m = mul i64 {wide}, {size}"));
                        if *constant == 0 {
                            lines.push(format!("  {name}{SUFFIX} = add i64 {from}, {name}{SUFFIX}.m"));
                        } else {
                            lines.push(format!("  {name}{SUFFIX}.c = add i64 {name}{SUFFIX}.m, {constant}"));
                            lines.push(format!("  {name}{SUFFIX} = add i64 {from}, {name}{SUFFIX}.c"));
                        }
                    }
                }
            }
        }
        replaced.insert(c.line, lines);
    }
    // the argument as bytes, once per family, at the function's start
    let mut entry: Vec<String> = Vec::new();
    let mut bytes_of: HashMap<usize, String> = HashMap::default();
    for name in &members {
        let (family, number) = good(name).unwrap();
        if bytes_of.contains_key(&number) {
            continue;
        }
        let (base, base_ty) = family.base.as_ref().unwrap();
        let space = family.space.as_deref().unwrap_or("addrspace(1)");
        if base_ty == &format!("i8 {space}*") {
            bytes_of.insert(number, base.clone());
        } else {
            entry.push(format!("  {base}{SUFFIX}.b8 = bitcast {base_ty} {base} to i8 {space}*"));
            bytes_of.insert(number, format!("{base}{SUFFIX}.b8"));
        }
    }
    entry.sort();
    entry.dedup();
    // what uses a member is handed the bytes, stepped and cast
    let mut made = 0usize;
    for index in 1..body.len() {
        if replaced.contains_key(&index) {
            continue;
        }
        let mut line = body[index].clone();
        if !members.iter().any(|name| !occurrences(&line, name).is_empty()) {
            continue;
        }
        if assignment(&line).is_some_and(|(_, rest)| rest.starts_with("phi ")) {
            return 0;
        }
        let mut lines = Vec::new();
        for name in &members {
            if occurrences(&line, name).is_empty() {
                continue;
            }
            let (family, number) = good(name).unwrap();
            let space = family.space.as_deref().unwrap_or("addrspace(1)");
            let ty = &candidates[name].ty;
            made += 1;
            let place = format!("{name}{SUFFIX}.p{made}");
            lines.push(format!("  {place} = getelementptr inbounds i8, i8 {space}* {}, i64 {name}{SUFFIX}", bytes_of[&number]));
            if ty == &format!("i8 {space}*") {
                line = replace_name(&line, name, &place);
            } else {
                let cast = format!("{name}{SUFFIX}.q{made}");
                lines.push(format!("  {cast} = bitcast i8 {space}* {place} to {ty}"));
                line = replace_name(&line, name, &cast);
            }
        }
        lines.push(line);
        replaced.insert(index, lines);
    }
    // (the argument's cast goes in front of the function's first instruction: behind the entry block's label, if
    // the text names that block, as it does when Apple's compiler kept the source's names)
    let first = (1..body.len())
        .find(|&index| {
            let line = body[index].trim();
            !line.is_empty() && !line.starts_with(';') && !line.split(';').next().unwrap_or("").trim_end().ends_with(':')
        })
        .unwrap_or(1);
    let mut out = Vec::with_capacity(body.len() + replaced.len() * 2);
    for (index, line) in body.iter().enumerate() {
        if index == first {
            out.extend(entry.iter().cloned());
        }
        match replaced.get(&index) {
            Some(lines) => out.extend(lines.iter().cloned()),
            None => out.push(line.clone()),
        }
    }
    *body = out;
    members.len()
}

/// For a module whose entry point is a vertex or a fragment function. A kernel is left as it was: the emitter
/// builds a kernel that it cannot build on bindings on its buffers' addresses instead (emit_tiers,
/// kernel_needs_forced_device_addresses), which is how Metal Performance Shaders' matrix kernels, with pointers of
/// this kind, have run on the card since they were first tried; a vertex or a fragment function has no such way.
pub(super) fn lower_buffer_cursors(san_ll: &str) -> Cow<'_, str> {
    let named = |name: &str| san_ll.lines().any(|line| line.starts_with(name));
    if named("!air.kernel") || !(named("!air.fragment") || named("!air.vertex")) {
        return Cow::Borrowed(san_ll);
    }
    lower_cursors_of_any_stage(san_ll)
}

fn lower_cursors_of_any_stage(san_ll: &str) -> Cow<'_, str> {
    if !(san_ll.contains("addrspace(1)* [") || san_ll.contains("addrspace(2)* [") || san_ll.contains("= select i1 ")) {
        return Cow::Borrowed(san_ll);
    }
    let lines: Vec<&str> = san_ll.lines().collect();
    let mut out: Vec<String> = Vec::with_capacity(lines.len());
    let mut types: Option<HashMap<&str, &str>> = None;
    let mut lowered = 0;
    let mut at = 0;
    while at < lines.len() {
        if !(lines[at].starts_with("define ") && lines[at].trim_end().ends_with('{')) {
            out.push(lines[at].to_string());
            at += 1;
            continue;
        }
        let end = (at..lines.len()).find(|&i| lines[i] == "}").unwrap_or(lines.len() - 1);
        let mut body: Vec<String> = lines[at..=end].iter().map(|line| (*line).to_string()).collect();
        lowered += lower_function(&mut body);
        // (what is left: the families that are not of one type throughout, counted in bytes)
        lowered += lower_function_bytes(&mut body, types.get_or_insert_with(|| named_types(san_ll)));
        out.extend(body);
        at = end + 1;
    }
    if lowered == 0 {
        return Cow::Borrowed(san_ll);
    }
    let mut text = out.join("\n");
    if san_ll.ends_with('\n') {
        text.push('\n');
    }
    Cow::Owned(text)
}

#[cfg(test)]
mod tests {
    use super::lower_cursors_of_any_stage as lower_buffer_cursors;

    #[test]
    fn only_a_vertex_or_a_fragment_function_is_rewritten() {
        let vertex = format!("{WALK}!air.vertex = !{{!0}}\n");
        let fragment = format!("{WALK}!air.fragment = !{{!0}}\n");
        let kernel = format!("{WALK}!air.kernel = !{{!0}}\n");
        assert!(matches!(super::lower_buffer_cursors(&vertex), std::borrow::Cow::Owned(_)));
        assert!(matches!(super::lower_buffer_cursors(&fragment), std::borrow::Cow::Owned(_)));
        assert!(matches!(super::lower_buffer_cursors(&kernel), std::borrow::Cow::Borrowed(_)));
        assert!(matches!(super::lower_buffer_cursors(WALK), std::borrow::Cow::Borrowed(_)));
    }

    /// The bisection of RenderBox's path functions, cut down to the pointers (written for this test).
    const WALK: &str = "define i32 @f(%S addrspace(1)* %0, i32 %1, i32 %2) {\n  \
        %4 = getelementptr inbounds %S, %S addrspace(1)* %0, i64 1\n  \
        br label %5\n\n\
        5:\n  \
        %6 = phi %S addrspace(1)* [ %13, %5 ], [ %4, %3 ]\n  \
        %7 = phi i32 [ %12, %5 ], [ %1, %3 ]\n  \
        %8 = zext i32 %7 to i64\n  \
        %9 = getelementptr inbounds %S, %S addrspace(1)* %6, i64 %8\n  \
        %10 = getelementptr inbounds %S, %S addrspace(1)* %9, i64 0, i32 0\n  \
        %11 = load i32, i32 addrspace(1)* %10, align 4, !tbaa !1\n  \
        %12 = lshr i32 %7, 1\n  \
        %c = icmp sgt i32 %11, %2\n  \
        %13 = select i1 %c, %S addrspace(1)* %6, %S addrspace(1)* %9\n  \
        %d = icmp sgt i32 %12, 1\n  \
        br i1 %d, label %5, label %14\n\n\
        14:\n  \
        %15 = phi %S addrspace(1)* [ %13, %5 ]\n  \
        %16 = getelementptr inbounds %S, %S addrspace(1)* %15, i64 -1, i32 1\n  \
        %17 = load i32, i32 addrspace(1)* %16, align 4\n  \
        %18 = bitcast %S addrspace(1)* %15 to i32 addrspace(1)*\n  \
        %19 = load i32, i32 addrspace(1)* %18, align 4\n  \
        %20 = add i32 %17, %19\n  \
        ret i32 %20\n}\n";

    #[test]
    fn a_walking_pointer_becomes_an_index() {
        let out = lower_buffer_cursors(WALK).into_owned();
        // the members carry numbers
        assert!(out.contains("  %4.bcur = add i64 0, 1\n"), "{out}");
        assert!(out.contains("  %6.bcur = phi i64 [ %13.bcur, %5 ], [ %4.bcur, %3 ]\n"), "{out}");
        assert!(out.contains("  %9.bcur = add i64 %6.bcur, %8\n"), "{out}");
        assert!(out.contains("  %13.bcur = select i1 %c, i64 %6.bcur, i64 %9.bcur\n"), "{out}");
        assert!(out.contains("  %15.bcur = phi i64 [ %13.bcur, %5 ]\n"), "{out}");
        // an access through a member indexes the argument
        assert!(out.contains("  %10 = getelementptr inbounds %S, %S addrspace(1)* %0, i64 %9.bcur, i32 0\n"), "{out}");
        assert!(out.contains("  %15.bcur.i1 = add i64 %15.bcur, -1\n"), "{out}");
        assert!(out.contains("  %16 = getelementptr inbounds %S, %S addrspace(1)* %0, i64 %15.bcur.i1, i32 1\n"), "{out}");
        // anything else is handed the element
        assert!(out.contains("  %15.bcur.p2 = getelementptr %S, %S addrspace(1)* %0, i64 %15.bcur\n"), "{out}");
        assert!(out.contains("  %18 = bitcast %S addrspace(1)* %15.bcur.p2 to i32 addrspace(1)*\n"), "{out}");
        // no pointer phi or select is left, the value phi and the attachments are as they were
        assert!(!out.contains("phi %S addrspace(1)*") && !out.contains("select i1 %c, %S"), "{out}");
        assert!(out.contains("  %7 = phi i32 [ %12, %5 ], [ %1, %3 ]\n"), "{out}");
        assert!(out.contains("  %11 = load i32, i32 addrspace(1)* %10, align 4, !tbaa !1\n"), "{out}");
        assert!(out.ends_with("ret i32 %20\n}\n"), "{out}");
        // and a second pass finds nothing to do
        assert!(matches!(lower_buffer_cursors(&out), std::borrow::Cow::Borrowed(_)));
    }

    #[test]
    fn what_is_not_one_argument_stepped_is_left() {
        // two arguments
        let two = "define i32 @f(%S addrspace(1)* %0, %S addrspace(1)* %1, i1 %2) {\n  \
            %4 = select i1 %2, %S addrspace(1)* %0, %S addrspace(1)* %1\n  \
            %5 = getelementptr inbounds %S, %S addrspace(1)* %4, i64 0, i32 0\n  \
            %6 = load i32, i32 addrspace(1)* %5, align 4\n  \
            ret i32 %6\n}\n";
        assert!(matches!(lower_buffer_cursors(two), std::borrow::Cow::Borrowed(_)));
        // a pointer that is loaded, not an argument
        let loaded = "define i32 @f(%S addrspace(1)* addrspace(1)* %0, i1 %1) {\n  \
            %3 = load %S addrspace(1)*, %S addrspace(1)* addrspace(1)* %0, align 8\n  \
            %4 = getelementptr inbounds %S, %S addrspace(1)* %3, i64 1\n  \
            %5 = select i1 %1, %S addrspace(1)* %3, %S addrspace(1)* %4\n  \
            %6 = getelementptr inbounds %S, %S addrspace(1)* %5, i64 0, i32 0\n  \
            %7 = load i32, i32 addrspace(1)* %6, align 4\n  \
            ret i32 %7\n}\n";
        assert!(matches!(lower_buffer_cursors(loaded), std::borrow::Cow::Borrowed(_)));
        // null
        let null = "define i32 @f(%S addrspace(1)* %0, i1 %1) {\n  \
            %3 = select i1 %1, %S addrspace(1)* %0, %S addrspace(1)* null\n  \
            %4 = getelementptr inbounds %S, %S addrspace(1)* %3, i64 0, i32 0\n  \
            %5 = load i32, i32 addrspace(1)* %4, align 4\n  \
            ret i32 %5\n}\n";
        assert!(matches!(lower_buffer_cursors(null), std::borrow::Cow::Borrowed(_)));
        // a pointer in function memory
        let local = "define i32 @f(%S* %0, i1 %1) {\n  \
            %3 = getelementptr inbounds %S, %S* %0, i64 1\n  \
            %4 = select i1 %1, %S* %0, %S* %3\n  \
            %5 = getelementptr inbounds %S, %S* %4, i64 0, i32 0\n  \
            %6 = load i32, i32* %5, align 4\n  \
            ret i32 %6\n}\n";
        assert!(matches!(lower_buffer_cursors(local), std::borrow::Cow::Borrowed(_)));
        // steps alone, with no phi and no select, are what the emitter has always taken
        let steps = "define i32 @f(%S addrspace(1)* %0, i64 %1) {\n  \
            %3 = getelementptr inbounds %S, %S addrspace(1)* %0, i64 %1\n  \
            %4 = getelementptr inbounds %S, %S addrspace(1)* %3, i64 0, i32 0\n  \
            %5 = load i32, i32 addrspace(1)* %4, align 4\n  \
            ret i32 %5\n}\n";
        assert!(matches!(lower_buffer_cursors(steps), std::borrow::Cow::Borrowed(_)));
    }

    /// The bisection of RenderBox's gradients over a `void *` buffer of stops, cut down (written for this test).
    const STOPS: &str = "%Stop = type { half, half }\n\
        %Wide = type { [3 x [2 x float]], <3 x float>, i8, %Stop }\n\
        %Hidden = type opaque\n\n\
        define half @f(i8 addrspace(1)* %0, i32 %1, i64 %2) {\n  \
        %4 = bitcast i8 addrspace(1)* %0 to %Stop addrspace(1)*\n  \
        br label %5\n\n\
        5:\n  \
        %6 = phi %Stop addrspace(1)* [ %4, %3 ], [ %13, %5 ]\n  \
        %7 = bitcast %Stop addrspace(1)* %6 to i8 addrspace(1)*\n  \
        %8 = getelementptr inbounds i8, i8 addrspace(1)* %7, i64 %2\n  \
        %9 = bitcast i8 addrspace(1)* %8 to half addrspace(1)*\n  \
        %10 = load half, half addrspace(1)* %9, align 2\n  \
        %c = fcmp ogt half %10, 0xH0000\n  \
        %12 = bitcast i8 addrspace(1)* %8 to %Stop addrspace(1)*\n  \
        %13 = select i1 %c, %Stop addrspace(1)* %12, %Stop addrspace(1)* %6\n  \
        br i1 %c, label %5, label %14\n\n\
        14:\n  \
        %15 = phi %Stop addrspace(1)* [ %13, %5 ]\n  \
        %16 = getelementptr inbounds %Stop, %Stop addrspace(1)* %15, i64 3, i32 1\n  \
        %17 = load half, half addrspace(1)* %16, align 2\n  \
        %18 = getelementptr inbounds %Stop, %Stop addrspace(1)* %15, i32 %1\n  \
        %19 = getelementptr inbounds %Stop, %Stop addrspace(1)* %18, i64 0, i32 0\n  \
        %20 = load half, half addrspace(1)* %19, align 2\n  \
        %21 = fadd half %17, %20\n  \
        ret half %21\n}\n";

    #[test]
    fn a_pointer_that_walks_bytes_through_casts_carries_bytes() {
        let out = lower_buffer_cursors(STOPS).into_owned();
        // the members carry bytes from the argument: a cast keeps them, a step adds its own
        assert!(out.contains("  %4.bcur = add i64 0, 0\n"), "{out}");
        assert!(out.contains("  %6.bcur = phi i64 [ %4.bcur, %3 ], [ %13.bcur, %5 ]\n"), "{out}");
        assert!(out.contains("  %7.bcur = add i64 %6.bcur, 0\n"), "{out}");
        assert!(out.contains("  %8.bcur.m = mul i64 %2, 1\n  %8.bcur = add i64 %7.bcur, %8.bcur.m\n"), "{out}");
        assert!(out.contains("  %13.bcur = select i1 %c, i64 %12.bcur, i64 %6.bcur\n"), "{out}");
        // a member and an index by number: the member's place and the element's size are in the bytes
        assert!(out.contains("  %16.bcur = add i64 %15.bcur, 14\n"), "{out}");
        assert!(out.contains("  %18.bcur.w = sext i32 %1 to i64\n  %18.bcur.m = mul i64 %18.bcur.w, 4\n  %18.bcur = add i64 %15.bcur, %18.bcur.m\n"), "{out}");
        assert!(out.contains("  %19.bcur = add i64 %18.bcur, 0\n"), "{out}");
        // a load goes through the argument's bytes, stepped and cast to what the member was
        assert!(out.contains("  %9.bcur.p1 = getelementptr inbounds i8, i8 addrspace(1)* %0, i64 %9.bcur\n  \
            %9.bcur.q1 = bitcast i8 addrspace(1)* %9.bcur.p1 to half addrspace(1)*\n  \
            %10 = load half, half addrspace(1)* %9.bcur.q1, align 2\n"), "{out}");
        assert!(out.contains("  %17 = load half, half addrspace(1)* %16.bcur.q2, align 2\n"), "{out}");
        assert!(out.contains("  %20 = load half, half addrspace(1)* %19.bcur.q3, align 2\n"), "{out}");
        // no pointer phi, select or cast of the family is left, and the types are as they were
        assert!(!out.contains("phi %Stop addrspace(1)*") && !out.contains("%Stop addrspace(1)* %12"), "{out}");
        assert!(out.starts_with("%Stop = type { half, half }\n"), "{out}");
        assert!(matches!(lower_buffer_cursors(&out), std::borrow::Cow::Borrowed(_)));
    }

    #[test]
    fn an_argument_that_is_not_bytes_is_cast_once_and_what_cannot_be_measured_is_left() {
        // the stops of a union in a constant buffer, reached by a member's place (RenderBox's Gradient::color)
        let constant = "%Stop = type { half, half }\n%Small = type { [8 x %Stop], [4 x float] }\n\n\
            define half @f(%Small addrspace(2)* %0, i64 %1, i1 %2) {\n  \
            %4 = getelementptr inbounds %Small, %Small addrspace(2)* %0, i64 0, i32 0, i64 1\n  \
            %5 = bitcast %Stop addrspace(2)* %4 to i8 addrspace(2)*\n  \
            %6 = getelementptr inbounds i8, i8 addrspace(2)* %5, i64 %1\n  \
            %7 = bitcast i8 addrspace(2)* %6 to %Stop addrspace(2)*\n  \
            %8 = select i1 %2, %Stop addrspace(2)* %4, %Stop addrspace(2)* %7\n  \
            %9 = getelementptr inbounds %Stop, %Stop addrspace(2)* %8, i64 0, i32 1\n  \
            %10 = load half, half addrspace(2)* %9, align 2\n  \
            ret half %10\n}\n";
        let out = lower_buffer_cursors(constant).into_owned();
        assert!(out.contains("{\n  %0.bcur.b8 = bitcast %Small addrspace(2)* %0 to i8 addrspace(2)*\n  %4.bcur = add i64 0, 4\n"), "{out}");
        assert!(out.contains("  %4.bcur = add i64 0, 4\n"), "{out}");
        assert!(out.contains("  %8.bcur = select i1 %2, i64 %4.bcur, i64 %7.bcur\n"), "{out}");
        assert!(out.contains("  %9.bcur = add i64 %8.bcur, 2\n"), "{out}");
        assert!(out.contains("  %9.bcur.p1 = getelementptr inbounds i8, i8 addrspace(2)* %0.bcur.b8, i64 %9.bcur\n"), "{out}");
        assert!(out.contains("  %10 = load half, half addrspace(2)* %9.bcur.q1, align 2\n"), "{out}");
        // a function whose entry block has a label gets the cast behind the label
        let labelled = constant.replace(") {\n  %4 = getelementptr", ") {\nentry:\n  %4 = getelementptr");
        let out = lower_buffer_cursors(&labelled).into_owned();
        assert!(out.contains("{\nentry:\n  %0.bcur.b8 = bitcast %Small addrspace(2)* %0 to i8 addrspace(2)*\n  %4.bcur = add i64 0, 4\n"), "{out}");
        // a type without a size: nothing is done
        let opaque = constant.replace("%Stop = type { half, half }", "%Stop = type opaque");
        assert!(matches!(lower_buffer_cursors(&opaque), std::borrow::Cow::Borrowed(_)));
        // a pointer of the family that comes from somewhere else: nothing is done
        let loaded = constant.replace(
            "  %4 = getelementptr inbounds %Small, %Small addrspace(2)* %0, i64 0, i32 0, i64 1\n",
            "  %p = bitcast %Small addrspace(2)* %0 to %Stop addrspace(2)* addrspace(2)*\n  \
               %4 = load %Stop addrspace(2)*, %Stop addrspace(2)* addrspace(2)* %p, align 8\n",
        );
        assert!(matches!(lower_buffer_cursors(&loaded), std::borrow::Cow::Borrowed(_)));
    }

    #[test]
    fn sizes_and_places_are_llvms() {
        use super::{named_types, size_align, step_into};
        let module = "%Stop = type { half, half }\n%Seg = type { i32, float, [2 x float], [2 x float], [2 x float] }\n\
            %Wide = type { [3 x [2 x float]], <3 x float>, i8, %Stop }\n%Packed = type <{ i8, i32, half }>\n\
            %Hidden = type opaque\n%\"struct.RB::A.1\" = type { i8, <4 x half>, i16 }\ndefine void @f() {\n}\n";
        let types = named_types(module);
        let size = |ty: &str| size_align(ty, &types, 0);
        assert_eq!(size("i8"), Some((1, 1)));
        assert_eq!(size("i1"), Some((1, 1)));
        assert_eq!(size("i64"), Some((8, 8)));
        assert_eq!(size("half"), Some((2, 2)));
        assert_eq!(size("float addrspace(1)*"), Some((8, 8)));
        // a vector is as large and as aligned as the next power of two of its bits
        assert_eq!(size("<2 x half>"), Some((4, 4)));
        assert_eq!(size("<3 x half>"), Some((8, 8)));
        assert_eq!(size("<3 x float>"), Some((16, 16)));
        assert_eq!(size("<4 x float>"), Some((16, 16)));
        assert_eq!(size("<2 x i32>"), Some((8, 8)));
        assert_eq!(size("[2 x float]"), Some((8, 4)));
        assert_eq!(size("[3 x <3 x float>]"), Some((48, 16)));
        assert_eq!(size("%Stop"), Some((4, 2)));
        assert_eq!(size("%Seg"), Some((32, 4)));
        // 24 bytes of floats, the vector at 32, the byte at 48, the stop at 50, and all of it a multiple of 16
        assert_eq!(size("%Wide"), Some((64, 16)));
        assert_eq!(size("%Packed"), Some((7, 1)));
        assert_eq!(size("{ i8, i32 }"), Some((8, 4)));
        assert_eq!(size("%\"struct.RB::A.1\""), Some((24, 8)));
        assert_eq!(size("%Hidden"), None);
        assert_eq!(size("%Unknown"), None);
        assert_eq!(size("void (i32)"), None);
        assert_eq!(step_into("%Seg", 2, &types), Some((8, "[2 x float]")));
        assert_eq!(step_into("%Seg", 4, &types), Some((24, "[2 x float]")));
        assert_eq!(step_into("%Seg", 5, &types), None);
        assert_eq!(step_into("%Wide", 1, &types), Some((32, "<3 x float>")));
        assert_eq!(step_into("%Wide", 3, &types), Some((50, "%Stop")));
        assert_eq!(step_into("%Packed", 2, &types), Some((5, "half")));
        assert_eq!(step_into("[8 x %Stop]", 3, &types), Some((12, "%Stop")));
        assert_eq!(step_into("<4 x half>", 3, &types), Some((6, "half")));
        assert_eq!(step_into("float", 0, &types), None);
    }

    #[test]
    fn a_choice_of_two_elements_and_a_narrow_index() {
        let pick = "define float @f(float addrspace(2)* %0, i1 %1, i32 %2) {\n  \
            %4 = getelementptr inbounds float, float addrspace(2)* %0, i32 %2\n  \
            %5 = getelementptr inbounds float, float addrspace(2)* %0, i64 3\n  \
            %6 = select i1 %1, float addrspace(2)* %4, float addrspace(2)* %5\n  \
            %7 = load float, float addrspace(2)* %6, align 4\n  \
            ret float %7\n}\n";
        let out = lower_buffer_cursors(pick).into_owned();
        assert!(out.contains("  %4.bcur.w = sext i32 %2 to i64\n  %4.bcur = add i64 0, %4.bcur.w\n"), "{out}");
        assert!(out.contains("  %5.bcur = add i64 0, 3\n"), "{out}");
        assert!(out.contains("  %6.bcur = select i1 %1, i64 %4.bcur, i64 %5.bcur\n"), "{out}");
        assert!(out.contains("  %6.bcur.p1 = getelementptr float, float addrspace(2)* %0, i64 %6.bcur\n"), "{out}");
        assert!(out.contains("  %7 = load float, float addrspace(2)* %6.bcur.p1, align 4\n"), "{out}");
    }
}
