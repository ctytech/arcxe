//! ArcXe (2026-11-29): a sampler picked from an array of samplers by a number that is known only when the function
//! runs, and the table of pointers ANGLE reaches such arrays through.
//!
//! Found by Khronos's WebGL conformance tests in a browser (`glsl/bugs/sampler-array-using-loop-index`,
//! `limits/gl-min-textures`): GLSL ES 1.00 lets a loop's index pick a member of `uniform sampler2D uni[2]`. The emitter
//! takes an array of samplers whose members are named by constants and an array of textures indexed however, and
//! refused a sampler indexed when the function runs ("cannot reinterpret load to non-bitcastable result Ptr(0)");
//! a browser that is refused a pipeline state ends its GPU process.
//!
//! Two rewrites of the text, each deliberately narrow, each leaving a function it does not fully understand alone:
//!
//! 1. **The table.** ANGLE does not index the arrays it is given. It fills a local struct with a pointer to each
//!    member and loads from that:
//!
//!    ```text
//!    %envs = alloca %struct.ANGLE_TextureEnvs                                  ; { [2 x { texture2d*, sampler* }] }
//!    store [2 x %struct._sampler_t addrspace(2)*]* %samplers, ... slot (0, sampler)       ; &samplers[0]
//!    %e = getelementptr inbounds [2 x ...], [2 x ...]* %samplers, i64 0, i64 1
//!    store %struct._sampler_t addrspace(2)** %e, ... slot (1, sampler)                    ; &samplers[1]
//!    ...
//!    %p = getelementptr inbounds %struct.ANGLE_TextureEnvs, ... %envs, i64 0, i32 0, i32 0, i64 %i, i32 1
//!    %w = load %"struct.metal::sampler"*, %"struct.metal::sampler"** %p
//!    %h = getelementptr inbounds %"struct.metal::sampler", %"struct.metal::sampler"* %w, i64 0, i32 0
//!    ```
//!
//!    A table every slot of which is stored once, before anything is loaded, with a pointer to a member of an array
//!    argument, says nothing the arrays do not: slot j of a row holds member j. So a load from it becomes the
//!    address of the member itself, in the form Apple's compiler gives a program that indexes the array directly,
//!    and the table goes:
//!
//!    ```text
//!    %arcxe.tb.samplers = bitcast [2 x %struct._sampler_t addrspace(2)*]* %samplers to [2 x %"struct.metal::sampler"]*
//!    %h = getelementptr inbounds [2 x %"struct.metal::sampler"], ... %arcxe.tb.samplers, i64 0, i64 %i, i32 0
//!    ```
//!
//! 2. **The sampler.** A sample whose sampler is `samplers[%i]` is made once for each member, each with a constant
//!    index, and the results are chosen from by the index: straight-line code, so the samples keep their
//!    derivatives, which a branch on the index would take from them.
//!
//!    ```text
//!    %r = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(... %t, ... %s, ...)    ; %s = samplers[%i]
//!    %v = extractvalue { <4 x float>, i8 } %r, 0
//!    ```
//!    becomes, for an array of two,
//!    ```text
//!    %arcxe.si.r.0 = call ... (... %t, ... <samplers[0]>, ...)
//!    %arcxe.si.r.1 = call ... (... %t, ... <samplers[1]>, ...)
//!    %arcxe.si.v.0 = extractvalue { <4 x float>, i8 } %arcxe.si.r.0, 0
//!    %arcxe.si.v.1 = extractvalue { <4 x float>, i8 } %arcxe.si.r.1, 0
//!    %arcxe.si.v.c1 = icmp eq i64 %i, 1
//!    %v = select i1 %arcxe.si.v.c1, <4 x float> %arcxe.si.v.1, <4 x float> %arcxe.si.v.0
//!    ```
//!
//! Typed pointers only (what Apple's compiler writes). An index outside the array reads member 0 after the rewrite,
//! where the original read whatever lay there.

use super::lex::split_top_level;
use crate::fxhash::HashMap;
use std::borrow::Cow;

const SAMPLER_HANDLE: &str = "%struct._sampler_t addrspace(2)*";
/// No more members than this are expanded: a sample for each is the cost.
const MAX_MEMBERS: u64 = 32;

fn is_name_char(c: char) -> bool {
    c.is_ascii_alphanumeric() || matches!(c, '.' | '_' | '-' | '$')
}

fn is_plain_local(name: &str) -> bool {
    name.len() > 1 && name.starts_with('%') && name[1..].chars().all(is_name_char)
}

/// Does `line` name the value `name` (as a whole name, not as the beginning of a longer one)?
fn mentions(line: &str, name: &str) -> bool {
    let mut from = 0;
    while let Some(at) = line[from..].find(name) {
        let end = from + at + name.len();
        if !line[end..].chars().next().is_some_and(is_name_char) {
            return true;
        }
        from = end;
    }
    false
}

/// `line` with every whole mention of `name` replaced by `with`.
fn rename(line: &str, name: &str, with: &str) -> String {
    let mut out = String::with_capacity(line.len() + with.len());
    let mut from = 0;
    while let Some(at) = line[from..].find(name) {
        let start = from + at;
        let end = start + name.len();
        out.push_str(&line[from..start]);
        if line[end..].chars().next().is_some_and(is_name_char) {
            out.push_str(name);
        } else {
            out.push_str(with);
        }
        from = end;
    }
    out.push_str(&line[from..]);
    out
}

/// `%x = <rest>` -> (`%x`, rest)
fn definition(line: &str) -> Option<(&str, &str)> {
    let (result, rest) = line.trim().split_once(" = ")?;
    is_plain_local(result).then_some((result, rest))
}

/// The instruction without what hangs behind it (`, align 8`, `, !tbaa !3`).
fn core(rest: &str) -> &str {
    let mut end = rest.len();
    for marker in [", align ", ", !"] {
        if let Some(at) = rest.find(marker) {
            end = end.min(at);
        }
    }
    rest[..end].trim()
}

/// `[N x T]` -> (N, T)
fn array_type(ty: &str) -> Option<(u64, &str)> {
    let inner = ty.trim().strip_prefix('[')?.strip_suffix(']')?;
    let (count, element) = inner.split_once(" x ")?;
    Some((count.trim().parse().ok()?, element.trim()))
}

struct Gep<'a> {
    source: &'a str,
    base: &'a str,
    indices: Vec<&'a str>,
}

/// `getelementptr [inbounds] T, T* %base, i64 0, ...` -> its source type, base and the indices after the first
/// (which must be a literal 0: the pointer itself is not stepped).
fn gep(rest: &str) -> Option<Gep<'_>> {
    let body = core(rest).strip_prefix("getelementptr ")?;
    let body = body.strip_prefix("inbounds ").unwrap_or(body);
    let parts = split_top_level(body, ',');
    if parts.len() < 3 {
        return None;
    }
    let source = parts[0];
    let base = parts[1].strip_prefix(source)?.trim().strip_prefix("* ")?;
    if !is_plain_local(base) || !matches!(parts[2], "i64 0" | "i32 0") {
        return None;
    }
    Some(Gep { source, base, indices: parts[3..].to_vec() })
}

/// `load T, T* %p` -> (T, %p)
fn load(rest: &str) -> Option<(&str, &str)> {
    let body = core(rest).strip_prefix("load ")?;
    let parts = split_top_level(body, ',');
    if parts.len() != 2 {
        return None;
    }
    let pointer = parts[1].strip_prefix(parts[0])?.trim().strip_prefix("* ")?;
    is_plain_local(pointer).then_some((parts[0], pointer))
}

/// `bitcast A %v to B` -> (A, %v, B)
fn bitcast(rest: &str) -> Option<(&str, &str, &str)> {
    let body = core(rest).strip_prefix("bitcast ")?;
    let (from, to) = body.rsplit_once(" to ")?;
    let (ty, value) = from.rsplit_once(' ')?;
    is_plain_local(value).then_some((ty.trim(), value, to.trim()))
}

fn lines_naming(body: &[String], name: &str, but: usize) -> Vec<usize> {
    (0..body.len()).filter(|&i| i != but && mentions(&body[i], name)).collect()
}

// --- 2. the sampler ------------------------------------------------------------------------------------------------

struct Picked {
    load_line: usize,
    gep_line: usize,
    sampler: String,
    array: String,     // `[N x T]`
    base: String,
    index: String,     // `i64 %i`
    tail: String,      // `, i32 0` or nothing
    count: u64,
}

/// A sampler loaded from `array[%i]`: the load, and the getelementptr it loads through.
fn picked_samplers(body: &[String]) -> Vec<Picked> {
    let mut found = Vec::new();
    for (line, text) in body.iter().enumerate() {
        let Some((sampler, rest)) = definition(text) else { continue };
        let Some((ty, pointer)) = load(rest) else { continue };
        if ty != SAMPLER_HANDLE {
            continue;
        }
        let Some(gep_line) = body.iter().position(|l| definition(l).is_some_and(|(name, _)| name == pointer)) else { continue };
        let Some(g) = definition(&body[gep_line]).and_then(|(_, rest)| gep(rest)) else { continue };
        let Some((count, _)) = array_type(g.source) else { continue };
        let (index, tail) = match g.indices.as_slice() {
            [index] => (*index, ""),
            [index, "i32 0"] => (*index, ", i32 0"),
            _ => continue,
        };
        let Some((_, value)) = index.split_once(' ') else { continue };
        if !is_plain_local(value) || count < 2 || count > MAX_MEMBERS {
            continue;
        }
        found.push(Picked {
            load_line: line,
            gep_line,
            sampler: sampler.to_string(),
            array: g.source.to_string(),
            base: g.base.to_string(),
            index: index.to_string(),
            tail: tail.to_string(),
            count,
        });
    }
    found
}

/// The members of `{ A, B }`.
fn aggregate_members(ty: &str) -> Option<Vec<&str>> {
    let inner = ty.trim().strip_prefix('{')?.strip_suffix('}')?;
    Some(split_top_level(inner, ','))
}

fn lower_picked_sampler(body: &mut Vec<String>, p: &Picked) -> bool {
    // the pointer feeds the load and nothing else; the sampler feeds calls and nothing else
    let pointer = definition(&body[p.gep_line]).map(|(name, _)| name.to_string()).unwrap_or_default();
    if lines_naming(body, &pointer, p.gep_line) != [p.load_line] {
        return false;
    }
    let calls = lines_naming(body, &p.sampler, p.load_line);
    if calls.is_empty() {
        return false;
    }
    // what each line becomes (a line that goes becomes nothing)
    let mut replace: HashMap<usize, Vec<String>> = HashMap::default();
    let (index_ty, index) = p.index.split_once(' ').unwrap_or(("i64", ""));
    for &call_line in &calls {
        let text = body[call_line].trim().to_string();
        let Some((result, rest)) = definition(&text) else { return false };
        let Some(call_at) = rest.find("call ") else { return false };
        let Some(callee_at) = rest.find(" @air.") else { return false };
        if callee_at < call_at + 5 {
            return false;
        }
        let ret = rest[call_at + 5..callee_at].trim();
        let users = lines_naming(body, result, call_line);
        let stem = format!("%arcxe.si.{}", &result[1..]);
        let mut made = Vec::new();
        for k in 0..p.count {
            made.push(format!(
                "  {stem}.{k}.p = getelementptr inbounds {}, {}* {}, i64 0, {index_ty} {k}{}",
                p.array, p.array, p.base, p.tail
            ));
            made.push(format!("  {stem}.{k}.h = load {SAMPLER_HANDLE}, {SAMPLER_HANDLE}* {stem}.{k}.p, align 8"));
            let one = rename(&rename(&text, &p.sampler, &format!("{stem}.{k}.h")), result, &format!("{stem}.{k}"));
            made.push(format!("  {one}"));
        }
        replace.insert(call_line, made);
        let members = aggregate_members(ret);
        for user in users {
            let user_text = body[user].trim().to_string();
            let Some((value, user_rest)) = definition(&user_text) else { return false };
            // `extractvalue RET %r, I` of an aggregate; nothing else is known what to make of
            let Some(members) = &members else { return false };
            let Some(body_text) = core(user_rest).strip_prefix("extractvalue ") else { return false };
            let Some((operand, member)) = body_text.rsplit_once(", ") else { return false };
            if operand != format!("{ret} {result}") {
                return false;
            }
            let Some(member_ty) = member.trim().parse::<usize>().ok().and_then(|i| members.get(i)) else { return false };
            let vstem = format!("%arcxe.si.{}", &value[1..]);
            let mut chosen = Vec::new();
            for k in 0..p.count {
                chosen.push(format!("  {vstem}.{k} = extractvalue {ret} {stem}.{k}, {}", member.trim()));
            }
            let mut so_far = format!("{vstem}.0");
            for k in 1..p.count {
                chosen.push(format!("  {vstem}.c{k} = icmp eq {index_ty} {index}, {k}"));
                let name = if k + 1 == p.count { value.to_string() } else { format!("{vstem}.s{k}") };
                chosen.push(format!("  {name} = select i1 {vstem}.c{k}, {member_ty} {vstem}.{k}, {member_ty} {so_far}"));
                so_far = name;
            }
            if replace.insert(user, chosen).is_some() {
                return false;
            }
        }
    }
    replace.insert(p.gep_line, Vec::new());
    replace.insert(p.load_line, Vec::new());
    let old = std::mem::take(body);
    for (line, text) in old.into_iter().enumerate() {
        match replace.remove(&line) {
            Some(with) => body.extend(with),
            None => body.push(text),
        }
    }
    true
}

fn lower_picked_samplers(body: &mut Vec<String>) -> usize {
    let mut lowered = 0;
    // (one at a time: the lines move)
    loop {
        let candidates = picked_samplers(body);
        let Some(done) = candidates.iter().position(|p| {
            let mut tried = body.clone();
            if lower_picked_sampler(&mut tried, p) {
                *body = tried;
                true
            } else {
                false
            }
        }) else {
            return lowered;
        };
        let _ = done;
        lowered += 1;
        if lowered > 64 {
            return lowered;
        }
    }
}

// --- 1. the table --------------------------------------------------------------------------------------------------

/// The pointers a type is made of, in order: one for a pointer, the members' for a struct, N times the element's
/// for an array. None for anything else (a table of this kind holds pointers and nothing more).
fn slots<'a>(ty: &'a str, types: &'a HashMap<String, String>, depth: u32) -> Option<Vec<&'a str>> {
    let ty = ty.trim();
    if depth > 8 {
        return None;
    }
    if ty.ends_with('*') {
        return Some(vec![ty]);
    }
    if let Some((count, element)) = array_type(ty) {
        let one = slots(element, types, depth + 1)?;
        if count == 0 || count > 4096 || one.len() as u64 * count > 16384 {
            return None;
        }
        let mut all = Vec::with_capacity(one.len() * count as usize);
        for _ in 0..count {
            all.extend(one.iter().copied());
        }
        return Some(all);
    }
    let body = types.get(ty)?;
    let inner = body.trim().strip_prefix('{')?.strip_suffix('}')?;
    let mut all = Vec::new();
    for member in split_top_level(inner, ',') {
        all.extend(slots(member, types, depth + 1)?);
    }
    Some(all)
}

struct Place {
    slot: usize,                            // the first slot it can be
    step: Option<(usize, u64, String)>,     // (slots between members, members, `i64 %i`) of the one index that is not a constant
}

/// Where in the table a getelementptr's indices lead: a slot, or a slot for each value of one index.
fn place(ty: &str, indices: &[&str], types: &HashMap<String, String>) -> Option<Place> {
    let mut ty = ty.trim().to_string();
    let mut at = Place { slot: 0, step: None };
    for index in indices {
        let (_, value) = index.split_once(' ')?;
        if let Some((count, element)) = array_type(&ty) {
            let size = slots(element, types, 0)?.len();
            if let Ok(k) = value.parse::<u64>() {
                if k >= count {
                    return None;
                }
                at.slot += size * k as usize;
            } else if is_plain_local(value) && at.step.is_none() {
                at.step = Some((size, count, index.to_string()));
            } else {
                return None;
            }
            ty = element.to_string();
        } else {
            let body = types.get(&ty)?;
            let inner = body.trim().strip_prefix('{')?.strip_suffix('}')?;
            let members = split_top_level(inner, ',');
            let m = value.parse::<usize>().ok()?;
            if m >= members.len() {
                return None;
            }
            for member in &members[..m] {
                at.slot += slots(member, types, 0)?.len();
            }
            ty = members[m].to_string();
        }
    }
    ty.ends_with('*').then_some(at)
}

/// What a slot was stored: member `member` of the array argument `array` (of type `[N x H]`).
#[derive(Clone)]
struct Member {
    array: String,
    array_ty: String,
    member: u64,
}

fn lower_table(body: &mut Vec<String>, table_line: usize, types: &HashMap<String, String>) -> bool {
    let Some((table, rest)) = definition(&body[table_line]).map(|(a, b)| (a.to_string(), b.to_string())) else { return false };
    let Some(table_ty) = core(&rest).strip_prefix("alloca ").map(|t| t.trim().to_string()) else { return false };
    let Some(all) = slots(&table_ty, types, 0).map(|s| s.len()) else { return false };
    let parameters = body[0].clone();
    let first_branch = body
        .iter()
        .position(|l| {
            let l = l.trim();
            l.starts_with("br ") || l.starts_with("switch ") || l.starts_with("ret ") || l.starts_with("unreachable")
        })
        .unwrap_or(body.len());

    // every pointer into the table: its place, and the line that makes it
    let mut pointers: Vec<(String, Place, usize)> = Vec::new();
    let mut gone: Vec<usize> = vec![table_line];
    let mut work = vec![(table.clone(), Place { slot: 0, step: None }, true)];
    let mut stored: HashMap<usize, (usize, String, String)> = HashMap::default();    // slot -> (line, type, value)
    let mut loads: Vec<(usize, String, String, Place)> = Vec::new();                // (line, result, type, place)
    while let Some((pointer, at, is_table)) = work.pop() {
        for user in lines_naming(body, &pointer, usize::MAX) {
            let text = body[user].trim().to_string();
            if definition(&text).is_some_and(|(name, _)| name == pointer) {
                continue;       // the line that makes it
            }
            if let Some(store) = text.strip_prefix("store ") {
                // store T %v, T* %pointer
                let parts = split_top_level(core(store), ',');
                let [value, target] = parts.as_slice() else { return false };
                if !target.ends_with(&format!(" {pointer}")) || mentions(value, &pointer) || at.step.is_some() || user >= first_branch {
                    return false;
                }
                let Some((ty, value)) = value.rsplit_once(' ') else { return false };
                if stored.insert(at.slot, (user, ty.trim().to_string(), value.to_string())).is_some() {
                    return false;
                }
                gone.push(user);
                continue;
            }
            if text.contains("@llvm.lifetime.") {
                gone.push(user);
                continue;
            }
            let Some((result, rest)) = definition(&text) else { return false };
            if let Some((_, value, to)) = bitcast(rest) {
                if value != pointer {
                    return false;
                }
                // a view of the same place (the store's or the load's own type), or the bytes for a lifetime marker
                if to != "i8*" && !to.ends_with("**") {
                    return false;
                }
                work.push((result.to_string(), Place { slot: at.slot, step: at.step.clone() }, false));
                pointers.push((result.to_string(), Place { slot: at.slot, step: at.step.clone() }, user));
                gone.push(user);
                continue;
            }
            if let Some(g) = gep(rest) {
                if !is_table || g.base != pointer || g.source != table_ty {
                    return false;
                }
                let Some(to) = place(&table_ty, &g.indices, types) else { return false };
                work.push((result.to_string(), Place { slot: to.slot, step: to.step.clone() }, false));
                pointers.push((result.to_string(), to, user));
                gone.push(user);
                continue;
            }
            if let Some((ty, from)) = load(rest) {
                if from != pointer || user < first_branch && stored.values().any(|(line, _, _)| *line > user) {
                    return false;
                }
                loads.push((user, result.to_string(), ty.to_string(), Place { slot: at.slot, step: at.step.clone() }));
                continue;
            }
            return false;
        }
    }
    if loads.is_empty() || stored.values().any(|(line, _, _)| loads.iter().any(|(l, _, _, _)| l < line)) {
        return false;
    }

    // what each slot holds
    let member_of = |slot: usize| -> Option<Member> {
        let (_, ty, value) = stored.get(&slot)?;
        if let Some(array_ty) = ty.strip_suffix('*') {
            // the array argument itself: its first member
            if array_type(array_ty).is_some() && mentions(&parameters, value) && is_plain_local(value) {
                return Some(Member { array: value.clone(), array_ty: array_ty.to_string(), member: 0 });
            }
        }
        let line = body.iter().position(|l| definition(l).is_some_and(|(name, _)| name == value))?;
        let g = gep(definition(&body[line])?.1)?;
        let [index] = g.indices.as_slice() else { return None };
        let member = index.split_once(' ')?.1.parse::<u64>().ok()?;
        let (count, _) = array_type(g.source)?;
        (member < count && mentions(&parameters, g.base)).then(|| Member { array: g.base.to_string(), array_ty: g.source.to_string(), member })
    };

    let mut replace: HashMap<usize, Vec<String>> = HashMap::default();
    let mut views: Vec<(String, String, String)> = Vec::new();      // (array, its type, the wrapper type): one cast each
    for (line, result, ty, at) in &loads {
        // the loaded pointer is to a wrapper struct around one handle, and is only looked into
        let Some(wrapper) = ty.strip_suffix('*') else { return false };
        let last = at.slot + at.step.as_ref().map_or(0, |(size, count, _)| size * (*count as usize - 1));
        if last >= all {
            return false;
        }
        let first = member_of(at.slot);
        let (member_index, m) = match (&at.step, first) {
            (None, Some(m)) => (format!("i64 {}", m.member), m),
            (Some((size, count, index)), Some(m)) => {
                // every member of the row holds the array's member of the same number
                for j in 0..*count {
                    match member_of(at.slot + size * j as usize) {
                        Some(other) if other.array == m.array && other.member == j => {}
                        _ => return false,
                    }
                }
                (index.clone(), m)
            }
            _ => return false,
        };
        let Some((count, _)) = array_type(&m.array_ty) else { return false };
        let view = format!("%arcxe.tb.{}", &m.array[1..]);
        if !views.iter().any(|(array, _, w)| *array == m.array && w == wrapper) {
            if views.iter().any(|(array, _, _)| *array == m.array) {
                return false;       // one array seen as two kinds of wrapper
            }
            views.push((m.array.clone(), m.array_ty.clone(), wrapper.to_string()));
        }
        for user in lines_naming(body, result, *line) {
            let text = body[user].trim().to_string();
            let Some((inner, rest)) = definition(&text) else { return false };
            let Some(g) = gep(rest) else { return false };
            if g.base != result || g.source != wrapper || g.indices != ["i32 0"] {
                return false;
            }
            let with = format!(
                "  {inner} = getelementptr inbounds [{count} x {wrapper}], [{count} x {wrapper}]* {view}, i64 0, {member_index}, i32 0"
            );
            if replace.insert(user, vec![with]).is_some() {
                return false;
            }
        }
        replace.insert(*line, Vec::new());
    }
    for line in gone {
        if replace.contains_key(&line) && line != table_line {
            return false;
        }
        replace.insert(line, Vec::new());
    }
    // the stored member pointers that nothing else uses go with the table
    for (_, _, value) in stored.values() {
        if let Some(line) = body.iter().position(|l| definition(l).is_some_and(|(name, _)| name == value)) {
            if lines_naming(body, value, line).iter().all(|user| replace.get(user).is_some_and(Vec::is_empty)) {
                replace.insert(line, Vec::new());
            }
        }
    }
    replace.insert(
        table_line,
        views.iter().map(|(array, array_ty, wrapper)| {
            let count = array_type(array_ty).map_or(0, |(count, _)| count);
            format!("  %arcxe.tb.{} = bitcast {array_ty}* {array} to [{count} x {wrapper}]*", &array[1..])
        }).collect(),
    );
    let old = std::mem::take(body);
    for (line, text) in old.into_iter().enumerate() {
        match replace.remove(&line) {
            Some(with) => body.extend(with),
            None => body.push(text),
        }
    }
    true
}

fn lower_tables(body: &mut Vec<String>, types: &HashMap<String, String>) -> usize {
    let mut lowered = 0;
    let mut from = 0;
    loop {
        let Some(line) = (from..body.len()).find(|&i| {
            definition(&body[i]).is_some_and(|(_, rest)| core(rest).strip_prefix("alloca ").is_some_and(|ty| types.contains_key(ty.trim())))
        }) else {
            return lowered;
        };
        let mut tried = body.clone();
        if lower_table(&mut tried, line, types) {
            *body = tried;
            lowered += 1;
            from = 0;
        } else {
            from = line + 1;
        }
        if lowered > 16 {
            return lowered;
        }
    }
}

pub(super) fn lower_dynamic_sampler_index(san_ll: &str) -> Cow<'_, str> {
    if !san_ll.contains(SAMPLER_HANDLE) || !san_ll.contains("getelementptr") {
        return Cow::Borrowed(san_ll);
    }
    let lines: Vec<&str> = san_ll.lines().collect();
    let mut types: HashMap<String, String> = HashMap::default();
    for line in &lines {
        if let Some((name, body)) = line.split_once(" = type ") {
            if name.starts_with('%') && body.trim().starts_with('{') {
                types.insert(name.trim().to_string(), body.trim().to_string());
            }
        }
    }
    let mut out: Vec<String> = Vec::with_capacity(lines.len());
    let mut lowered = 0;
    let mut at = 0;
    while at < lines.len() {
        if !lines[at].starts_with("define ") {
            out.push(lines[at].to_string());
            at += 1;
            continue;
        }
        let end = (at..lines.len()).find(|&i| lines[i] == "}").unwrap_or(lines.len() - 1);
        let mut body: Vec<String> = lines[at..=end].iter().map(|l| l.to_string()).collect();
        if body.iter().any(|l| l.contains(SAMPLER_HANDLE)) {
            lowered += lower_tables(&mut body, &types);
            lowered += lower_picked_samplers(&mut body);
        }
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
    use super::lower_dynamic_sampler_index;

    const TYPES: &str = "%struct._texture_2d_t = type opaque\n%struct._sampler_t = type opaque\n\
%struct.Envs = type { %\"struct.metal::array\" }\n\
%\"struct.metal::array\" = type { [2 x %struct.Env] }\n\
%struct.Env = type { %\"struct.metal::texture2d\"*, %\"struct.metal::sampler\"* }\n\
%\"struct.metal::texture2d\" = type { %struct._texture_2d_t addrspace(1)* }\n\
%\"struct.metal::sampler\" = type { %struct._sampler_t addrspace(2)* }\n";

    const DIRECT: &str = "define <4 x float> @f(<2 x float> %uv, [2 x %struct._texture_2d_t addrspace(1)*]* byval([2 x %struct._texture_2d_t addrspace(1)*]) %texs, [2 x %struct._sampler_t addrspace(2)*]* byval([2 x %struct._sampler_t addrspace(2)*]) %samps, i64 %i) {\n\
entry:\n  \
%e = bitcast [2 x %struct._sampler_t addrspace(2)*]* %samps to [2 x %\"struct.metal::sampler\"]*\n  \
%p = getelementptr inbounds [2 x %\"struct.metal::sampler\"], [2 x %\"struct.metal::sampler\"]* %e, i64 0, i64 %i, i32 0\n  \
%s = load %struct._sampler_t addrspace(2)*, %struct._sampler_t addrspace(2)** %p, align 8, !tbaa !3\n  \
%q = getelementptr inbounds [2 x %struct._texture_2d_t addrspace(1)*], [2 x %struct._texture_2d_t addrspace(1)*]* %texs, i64 0, i64 0\n  \
%t = load %struct._texture_2d_t addrspace(1)*, %struct._texture_2d_t addrspace(1)** %q, align 8\n  \
%r = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture readonly %t, %struct._sampler_t addrspace(2)* nocapture readonly %s, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0) #2\n  \
%v = extractvalue { <4 x float>, i8 } %r, 0\n  \
ret <4 x float> %v\n\
}\n";

    #[test]
    fn a_sampler_picked_when_the_function_runs_is_sampled_once_for_each_member() {
        let ll = format!("{TYPES}{DIRECT}");
        let out = lower_dynamic_sampler_index(&ll).into_owned();
        // the pick is gone: every member is named by a constant
        assert!(!out.contains("i64 0, i64 %i, i32 0"), "{out}");
        assert!(!out.contains(" %s,") && !out.contains(" %s = "), "{out}");
        for k in 0..2 {
            assert!(out.contains(&format!("%arcxe.si.r.{k}.p = getelementptr inbounds [2 x %\"struct.metal::sampler\"], [2 x %\"struct.metal::sampler\"]* %e, i64 0, i64 {k}, i32 0")), "{out}");
            assert!(out.contains(&format!("readonly %arcxe.si.r.{k}.h, <2 x float> %uv")), "{out}");
            assert!(out.contains(&format!("%arcxe.si.v.{k} = extractvalue {{ <4 x float>, i8 }} %arcxe.si.r.{k}, 0")), "{out}");
        }
        assert_eq!(out.matches("@air.sample_texture_2d.v4f32(").count(), 2, "{out}");
        assert!(out.contains("%arcxe.si.v.c1 = icmp eq i64 %i, 1"), "{out}");
        assert!(out.contains("%v = select i1 %arcxe.si.v.c1, <4 x float> %arcxe.si.v.1, <4 x float> %arcxe.si.v.0"), "{out}");
        // what comes after is as it was, and the texture's own load too
        assert!(out.contains("ret <4 x float> %v") && out.contains("%t = load %struct._texture_2d_t addrspace(1)*"), "{out}");
    }

    #[test]
    fn a_sampler_named_by_a_constant_and_a_sampler_used_otherwise_are_left_alone() {
        let constant = format!("{TYPES}{}", DIRECT.replace("i64 0, i64 %i, i32 0", "i64 0, i64 1, i32 0"));
        assert!(matches!(lower_dynamic_sampler_index(&constant), std::borrow::Cow::Borrowed(_)));
        // the sampler also goes somewhere this does not know (a store): nothing is touched
        let escapes = format!("{TYPES}{}", DIRECT.replace("  %v = extractvalue", "  store %struct._sampler_t addrspace(2)* %s, %struct._sampler_t addrspace(2)** %p, align 8\n  %v = extractvalue"));
        assert!(matches!(lower_dynamic_sampler_index(&escapes), std::borrow::Cow::Borrowed(_)));
        // the call's result is used as a whole: nothing is touched
        let whole = format!("{TYPES}{}", DIRECT.replace("ret <4 x float> %v", "%w = insertvalue { <4 x float>, i8 } %r, i8 0, 1\n  ret <4 x float> %v"));
        assert!(matches!(lower_dynamic_sampler_index(&whole), std::borrow::Cow::Borrowed(_)));
    }

    const TABLE: &str = "define <4 x float> @f(<2 x float> %uv, [2 x %struct._texture_2d_t addrspace(1)*]* byval([2 x %struct._texture_2d_t addrspace(1)*]) %texs, [2 x %struct._sampler_t addrspace(2)*]* byval([2 x %struct._sampler_t addrspace(2)*]) %samps, i64 %i) {\n\
entry:\n  \
%envs = alloca %struct.Envs, align 8\n  \
%0 = bitcast %struct.Envs* %envs to i8*\n  \
call void @llvm.lifetime.start.p0i8(i64 32, i8* nonnull %0) #6\n  \
%1 = bitcast %struct.Envs* %envs to [2 x %struct._texture_2d_t addrspace(1)*]**\n  \
store [2 x %struct._texture_2d_t addrspace(1)*]* %texs, [2 x %struct._texture_2d_t addrspace(1)*]** %1, align 8, !tbaa !33\n  \
%sampler = getelementptr inbounds %struct.Envs, %struct.Envs* %envs, i64 0, i32 0, i32 0, i64 0, i32 1\n  \
%2 = bitcast %\"struct.metal::sampler\"** %sampler to [2 x %struct._sampler_t addrspace(2)*]**\n  \
store [2 x %struct._sampler_t addrspace(2)*]* %samps, [2 x %struct._sampler_t addrspace(2)*]** %2, align 8, !tbaa !36\n  \
%a1 = getelementptr inbounds [2 x %struct._texture_2d_t addrspace(1)*], [2 x %struct._texture_2d_t addrspace(1)*]* %texs, i64 0, i64 1\n  \
%texture14 = getelementptr inbounds %struct.Envs, %struct.Envs* %envs, i64 0, i32 0, i32 0, i64 1, i32 0\n  \
%3 = bitcast %\"struct.metal::texture2d\"** %texture14 to %struct._texture_2d_t addrspace(1)***\n  \
store %struct._texture_2d_t addrspace(1)** %a1, %struct._texture_2d_t addrspace(1)*** %3, align 8, !tbaa !33\n  \
%a2 = getelementptr inbounds [2 x %struct._sampler_t addrspace(2)*], [2 x %struct._sampler_t addrspace(2)*]* %samps, i64 0, i64 1\n  \
%sampler19 = getelementptr inbounds %struct.Envs, %struct.Envs* %envs, i64 0, i32 0, i32 0, i64 1, i32 1\n  \
%4 = bitcast %\"struct.metal::sampler\"** %sampler19 to %struct._sampler_t addrspace(2)***\n  \
store %struct._sampler_t addrspace(2)** %a2, %struct._sampler_t addrspace(2)*** %4, align 8, !tbaa !36\n  \
br label %body\n\
\n\
body:\n  \
%texture.i = getelementptr inbounds %struct.Envs, %struct.Envs* %envs, i64 0, i32 0, i32 0, i64 %i, i32 0\n  \
%8 = load %\"struct.metal::texture2d\"*, %\"struct.metal::texture2d\"** %texture.i, align 8, !tbaa !33\n  \
%sampler.i = getelementptr inbounds %struct.Envs, %struct.Envs* %envs, i64 0, i32 0, i32 0, i64 %i, i32 1\n  \
%9 = load %\"struct.metal::sampler\"*, %\"struct.metal::sampler\"** %sampler.i, align 8, !tbaa !36\n  \
%sp = getelementptr inbounds %\"struct.metal::sampler\", %\"struct.metal::sampler\"* %9, i64 0, i32 0\n  \
%s = load %struct._sampler_t addrspace(2)*, %struct._sampler_t addrspace(2)** %sp, align 8, !tbaa.struct !37\n  \
%tp = getelementptr inbounds %\"struct.metal::texture2d\", %\"struct.metal::texture2d\"* %8, i64 0, i32 0\n  \
%t = load %struct._texture_2d_t addrspace(1)*, %struct._texture_2d_t addrspace(1)** %tp, align 8, !tbaa !40\n  \
%r = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture readonly %t, %struct._sampler_t addrspace(2)* nocapture readonly %s, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0) #5\n  \
%v = extractvalue { <4 x float>, i8 } %r, 0\n  \
call void @llvm.lifetime.end.p0i8(i64 32, i8* nonnull %0) #6\n  \
ret <4 x float> %v\n\
}\n";

    #[test]
    fn a_table_of_pointers_to_the_members_of_two_arrays_becomes_the_arrays() {
        let ll = format!("{TYPES}{TABLE}");
        let out = lower_dynamic_sampler_index(&ll).into_owned();
        // the table and everything that filled it are gone
        assert!(!out.contains("alloca") && !out.contains("%envs") && !out.contains("llvm.lifetime") && !out.contains("store "), "{out}");
        // the texture: the array itself, indexed when the function runs, in the form the compiler gives a direct index
        assert!(out.contains("%arcxe.tb.texs = bitcast [2 x %struct._texture_2d_t addrspace(1)*]* %texs to [2 x %\"struct.metal::texture2d\"]*"), "{out}");
        assert!(out.contains("%tp = getelementptr inbounds [2 x %\"struct.metal::texture2d\"], [2 x %\"struct.metal::texture2d\"]* %arcxe.tb.texs, i64 0, i64 %i, i32 0"), "{out}");
        // the sampler: through the second rewrite, once for each member
        assert!(out.contains("%arcxe.tb.samps = bitcast [2 x %struct._sampler_t addrspace(2)*]* %samps to [2 x %\"struct.metal::sampler\"]*"), "{out}");
        assert!(!out.contains("%arcxe.tb.samps, i64 0, i64 %i"), "{out}");
        assert_eq!(out.matches("@air.sample_texture_2d.v4f32(").count(), 2, "{out}");
        assert!(out.contains("%v = select i1 %arcxe.si.v.c1, <4 x float> %arcxe.si.v.1, <4 x float> %arcxe.si.v.0"), "{out}");
    }

    #[test]
    fn a_table_that_is_not_only_that_is_left_alone() {
        // a slot stored twice
        let twice = format!("{TYPES}{}", TABLE.replace("  br label %body\n", "  store %struct._sampler_t addrspace(2)** %a2, %struct._sampler_t addrspace(2)*** %4, align 8\n  br label %body\n"));
        assert!(!lower_dynamic_sampler_index(&twice).contains("%arcxe.tb."));
        // a row whose second member points at the first member of the array: the index would name the wrong one
        let crossed = format!("{TYPES}{}", TABLE.replace("%samps, i64 0, i64 1\n", "%samps, i64 0, i64 0\n"));
        assert!(!lower_dynamic_sampler_index(&crossed).contains("%arcxe.tb."));
        // the table's address handed to a call
        let handed = format!("{TYPES}{}", TABLE.replace("  br label %body\n", "  call void @g(%struct.Envs* %envs)\n  br label %body\n"));
        assert!(!lower_dynamic_sampler_index(&handed).contains("%arcxe.tb."));
        // a slot loaded before it is stored
        let early = format!("{TYPES}{}", TABLE.replace("  %1 = bitcast %struct.Envs* %envs to [2 x %struct._texture_2d_t addrspace(1)*]**\n", "  %x = getelementptr inbounds %struct.Envs, %struct.Envs* %envs, i64 0, i32 0, i32 0, i64 1, i32 1\n  %y = load %\"struct.metal::sampler\"*, %\"struct.metal::sampler\"** %x, align 8\n  %1 = bitcast %struct.Envs* %envs to [2 x %struct._texture_2d_t addrspace(1)*]**\n"));
        assert!(!lower_dynamic_sampler_index(&early).contains("%arcxe.tb."));
    }
}
