//! `gen`: write the lifted program as ~1 MB C chunks plus a dispatch table.

use crate::image::Image;
use crate::lift::{Emitter, Program};
use std::collections::BTreeMap;
use std::fmt::Write as _;

const CHUNK: usize = 1 << 20;
const COLD_LINES: usize = 20000;
const SPLIT_LINES: usize = 20000;
const PART_LINES: usize = 8000;

pub fn run(img: &Image, out: &str) {
    let t0 = std::time::Instant::now();
    let p = Program::analyze(img);
    eprintln!("analyzed {} functions in {:.1}s, {} problems", p.funcs.len(), t0.elapsed().as_secs_f32(), p.problems.len());
    std::fs::create_dir_all(out).unwrap();
    for e in std::fs::read_dir(out).unwrap().flatten() {
        let n = e.file_name().to_string_lossy().to_string();
        if (n.starts_with("chunk_") || n.starts_with("cold_")) && (n.ends_with(".c") || n.ends_with(".ll") || n.ends_with(".ll.gz")) { std::fs::remove_file(e.path()).unwrap(); }
    }
    std::fs::write(format!("{}/problems.txt", out), p.problems.join("\n") + "\n").unwrap();

    let mut unimpl: BTreeMap<String, u32> = BTreeMap::new();
    let mut nchunk = 0;
    let mut total = 0usize;
    let mut em = Emitter::new(&p);
    let mut body = String::new();
    // Chunk functions as LLVM IR (chunk_N.ll.gz, compiled with `clang -x ir`); cold files stay C for now.
    // HMLIFT_EMIT=c: C chunks (A/B switch until the IR path is proven on devices).
    let ir_mode = std::env::var("HMLIFT_EMIT").ok().as_deref() != Some("c");
    let mut ire = crate::ir::IrEmitter::new(&p);
    let mut irbody = String::new();
    let mut irdefs: std::collections::BTreeSet<String> = Default::default();
    let mut irtotal = 0usize;
    let flush_ir = |irbody: &mut String, ire: &mut crate::ir::IrEmitter, irdefs: &mut std::collections::BTreeSet<String>, n: usize, irtotal: &mut usize| {
        if irbody.is_empty() { return; }
        let mut s = String::from(crate::ir::PRELUDE);
        for c in std::mem::take(&mut ire.calls) {
            if !irdefs.contains(&c) { let _ = writeln!(s, "declare i64 @{}(i32, i32, i32, i32)", c); }
        }
        s.push('\n');
        s.push_str(irbody);
        s.push_str(crate::ir::EPILOGUE);
        *irtotal += s.len();
        write_gz(&format!("{}/chunk_{:04}.ll.gz", out, n), &s);
        irbody.clear();
        irdefs.clear();
    };
    let flush = |body: &mut String, em: &mut Emitter, nchunk: &mut usize, total: &mut usize| {
        if body.is_empty() { return; }
        let mut s = String::from("#include \"hm.h\"\n");
        for c in std::mem::take(&mut em.calls) {
            let _ = writeln!(s, "HM_FN({});", c);
        }
        s.push('\n');
        s.push_str(body);
        *total += s.len();
        std::fs::write(format!("{}/chunk_{:04}.c", out, *nchunk), s).unwrap();
        *nchunk += 1;
        body.clear();
    };
    let mut slot_stats: BTreeMap<&'static str, (u64, u64)> = BTreeMap::new();
    let mut ncold = 0;
    for fc in &p.funcs {
        let mut e2 = Emitter::new(&p);
        e2.emit_func(fc);
        let code = e2.take();
        for (k, v) in e2.unimpl() { *unimpl.entry(k.clone()).or_default() += v; }
        for (k, (n, c)) in &e2.slot_stats { let e = slot_stats.entry(*k).or_insert((0u64, 0u64)); e.0 += n; e.1 += c; }
        if code.matches('\n').count() > COLD_LINES && ir_mode {
            // Huge function: a driver (cold_N.ll.gz) and part functions (cold_N_pKK.ll.gz) of ~HMLIFT_PART_LINES
            // IR lines each, compiled at a lower -O by the build.
            let lines = std::env::var("HMLIFT_PART_LINES").ok().and_then(|v| v.parse().ok()).unwrap_or(30000);
            let mut e3 = crate::ir::IrEmitter::new(&p);
            let tc = std::time::Instant::now();
            e3.emit_func(fc, true, Some(lines));
            if std::env::var_os("HMLIFT_TIMING").is_some() { eprintln!("cold {}: {:.2} s", fc.f.name, tc.elapsed().as_secs_f32()); }
            let me = format!("F_{:08x}", fc.f.addr);
            let mut decl = String::new();
            for c in &e3.calls { if *c != me { let _ = writeln!(decl, "declare i64 @{}(i32, i32, i32, i32)", c); } }
            let mut files = vec![e3.take()];
            files.extend(std::mem::take(&mut e3.parts));
            for (n, f) in files.iter().enumerate() {
                let mut s = String::from(crate::ir::PRELUDE);
                s.push_str(&decl);
                if n > 0 { let _ = writeln!(s, "declare i64 @{}(i32, i32, i32, i32)", me); }
                s.push('\n');
                s.push_str(f);
                s.push_str(crate::ir::EPILOGUE);
                irtotal += s.len();
                let name = if n == 0 { format!("{}/cold_{:04}.ll.gz", out, ncold) } else { format!("{}/cold_{:04}_p{:02}.ll.gz", out, ncold, n - 1) };
                write_gz(&name, &s);
            }
            ncold += 1;
            continue;
        }
        if code.matches('\n').count() > COLD_LINES {
            // Huge function: its own file(s), compiled at a lower -O by the build.
            let mut pre = String::from("#include \"hm.h\"\n");
            for c in &e2.calls { let _ = writeln!(pre, "HM_FN({});", c); }
            pre.push('\n');
            let files = if code.matches('\n').count() > SPLIT_LINES {
                split_func(&code, fc.f.addr, PART_LINES)
            } else {
                vec![code.clone()]
            };
            for (n, f) in files.iter().enumerate() {
                let s = format!("{}{}", pre, f);
                total += s.len();
                let name = if n == 0 { format!("{}/cold_{:04}.c", out, ncold) } else { format!("{}/cold_{:04}_p{:02}.c", out, ncold, n - 1) };
                std::fs::write(name, s).unwrap();
            }
            ncold += 1;
            continue;
        }
        if ir_mode {
            ire.emit_func(fc, true, None);
            irbody.push_str(&ire.take());
            irdefs.insert(format!("F_{:08x}", fc.f.addr));
            for (k, v) in ire.unimpl() { *unimpl.entry(format!("ir: {}", k)).or_default() += v; }
        }
        em.calls.extend(std::mem::take(&mut e2.calls));
        body.push_str(&code);
        if body.len() >= CHUNK {
            if ir_mode { flush_ir(&mut irbody, &mut ire, &mut irdefs, nchunk, &mut irtotal); em.calls.clear(); body.clear(); nchunk += 1; }
            else { flush(&mut body, &mut em, &mut nchunk, &mut total); }
        }
    }
    if ir_mode {
        if !body.is_empty() { flush_ir(&mut irbody, &mut ire, &mut irdefs, nchunk, &mut irtotal); nchunk += 1; }
        eprintln!("IR chunks: {:.1} MB", irtotal as f64 / 1e6);
    } else {
        flush(&mut body, &mut em, &mut nchunk, &mut total);
    }
    eprintln!("cold files (> {} lines): {}", COLD_LINES, ncold);

    // Dispatch table: lifted functions + PLT import stubs, sorted by address.
    let mut d = String::from("#include \"hm.h\"\n");
    let mut ents: Vec<(u32, String)> = p.funcs.iter().map(|f| (f.f.addr, format!("F_{:08x}", f.f.addr))).collect();
    for (a, n) in &img.imports { ents.push((*a, format!("I_{}", n))); }
    ents.sort();
    for (_, n) in &ents { let _ = writeln!(d, "HM_FN({});", n); }
    let _ = writeln!(d, "const HmEnt hm_dispatch[] = {{");
    for (a, n) in &ents { let _ = writeln!(d, "  {{ {:#x}u, {} }},", a, n); }
    let _ = writeln!(d, "}};\nconst unsigned hm_dispatch_n = {};", ents.len());
    if ir_mode {
        // same table as LLVM IR ({ i32, ptr } has HmEnt's layout): no C left to compile on the device
        let mut s = String::new();
        for (_, n) in &ents { let _ = writeln!(s, "declare i64 @{}(i32, i32, i32, i32)", n); }
        let _ = write!(s, "@hm_dispatch = constant [{} x {{ i32, ptr }}] [", ents.len());
        for (k, (a, n)) in ents.iter().enumerate() {
            let _ = write!(s, "{}{{ i32, ptr }} {{ i32 {}, ptr @{} }}", if k == 0 { "" } else { ", " }, *a as i32, n);
        }
        let _ = writeln!(s, "], align 8\n@hm_dispatch_n = constant i32 {}, align 4", ents.len());
        s.push_str(crate::ir::EPILOGUE);
        write_gz(&format!("{}/dispatch.ll.gz", out), &s);
    } else {
        std::fs::write(format!("{}/dispatch.c", out), d).unwrap();
    }

    // Import list for the runtime.
    let mut il = String::new();
    for (a, n) in &img.imports { let _ = writeln!(il, "{:#x} {}", a, n); }
    std::fs::write(format!("{}/imports.txt", out), il).unwrap();

    // Stack-slot promotion report (lift.rs private_slots): what stayed in guest memory and why.
    let mut ss: Vec<_> = slot_stats.iter().collect();
    ss.sort_by(|a, b| (b.1).1.cmp(&(a.1).1));
    let mut s = String::from("frame accesses  count  reason (function: whole frame kept; slot: one slot kept)
");
    for (k, (n, a)) in ss { let _ = writeln!(s, "{:>13} {:>6}  {}", a, n, k); }
    std::fs::write(format!("{}/slots.txt", out), &s).unwrap();
    eprint!("{}", s);

    let mut u = String::new();
    for (k, v) in &unimpl { let _ = writeln!(u, "{:>7} {}", v, k); }
    std::fs::write(format!("{}/unimpl.txt", out), &u).unwrap();
    eprintln!("wrote {} chunks, {:.1} MB C in {:.1}s; unimplemented forms: {}", nchunk, total as f64 / 1e6, t0.elapsed().as_secs_f32(), unimpl.len());
    eprint!("{}", u);
}

const ST_TYPE: &str = "#ifndef HM_ST\n#define HM_ST\ntypedef struct {\n  u32 eax, ecx, edx, ebx, esp, ebp, esi, edi, fk, fa, fb, fr, fc, nx;\n  double fda, fdb, F0, F1, F2, F3, F4, F5, F6, F7;\n  u64 X0, X1, X2, X3, X4, X5, X6, X7, ret;\n} HmSt;\n#endif\n";
const ST_U32: [&str; 13] = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi", "fk", "fa", "fb", "fr", "fc"];
const ST_F64: [&str; 10] = ["fda", "fdb", "F0", "F1", "F2", "F3", "F4", "F5", "F6", "F7"];
const ST_U64: [&str; 8] = ["X0", "X1", "X2", "X3", "X4", "X5", "X6", "X7"];

fn label_addr(line: &str) -> Option<u32> {
    let l = line.strip_prefix("L_")?.strip_suffix(':')?;
    u32::from_str_radix(l, 16).ok()
}

/// Split one emitted function into a root (index 0) plus part functions, each holding a contiguous
/// range of blocks. Registers, flags and x87/xmm locals live in an HmSt between parts; a jump into
/// another part saves state and returns to the root loop with the target in `nx`.
fn split_func(code: &str, addr: u32, part_lines: usize) -> Vec<String> {
    let lines: Vec<&str> = code.lines().collect();
    let first = lines.iter().position(|l| label_addr(l).is_some()).expect("no labels");
    let last = lines.iter().rposition(|l| *l == "}").expect("no closing brace");
    let body = &lines[first..last];
    // Group lines into blocks, blocks into parts.
    let mut parts: Vec<(u32, Vec<&str>)> = Vec::new();
    for l in body {
        if let Some(a) = label_addr(l) {
            if parts.last().map_or(true, |p| p.1.len() >= part_lines) {
                parts.push((a, Vec::new()));
            }
        }
        parts.last_mut().unwrap().1.push(l);
    }
    let own: Vec<std::collections::HashSet<u32>> = parts.iter().map(|(_, ls)| ls.iter().filter_map(|l| label_addr(l)).collect()).collect();
    let owner = |a: u32| parts.iter().rposition(|(s, _)| *s <= a).unwrap_or(0);
    // Entries per part: its first block plus every block jumped to from another part.
    let mut entries: Vec<std::collections::BTreeSet<u32>> = parts.iter().map(|(s, _)| [*s].into_iter().collect()).collect();
    let goto_targets = |l: &str| -> Vec<u32> {
        let mut v = Vec::new();
        let mut from = 0;
        while let Some(p) = l[from..].find("goto L_") {
            let st = from + p + 7;
            if let Ok(a) = u32::from_str_radix(&l[st..st + 8], 16) { v.push(a); }
            from = st + 8;
        }
        v
    };
    for (n, (_, ls)) in parts.iter().enumerate() {
        for l in ls {
            for t in goto_targets(l) {
                if !own[n].contains(&t) { entries[owner(t)].insert(t); }
            }
        }
    }
    let load = {
        let mut s = String::new();
        for n in ST_U32 { let _ = writeln!(s, "  u32 {0} = s->{0};", n); }
        for n in ST_F64 { let _ = writeln!(s, "  double {0} = s->{0};", n); }
        for n in ST_U64 { let _ = writeln!(s, "  u64 {0} = s->{0};", n); }
        s
    };
    let store = {
        let mut s = String::new();
        for n in ST_U32.iter().chain(ST_F64.iter()).chain(ST_U64.iter()) { let _ = write!(s, " s->{0} = {0};", n); }
        s
    };
    let mut files = Vec::new();
    // Root.
    let mut root = String::from(ST_TYPE);
    for n in 0..parts.len() { let _ = writeln!(root, "int P_{:08x}_{}(HmSt *s);", addr, n); }
    let _ = writeln!(root, "{}\n{} {{", lines[0], lines[1].trim_end_matches(" {"));
    let _ = writeln!(root, "  HmSt s = {{0}}; s.esp = esp; s.eax = eax; s.ecx = ecx; s.edx = edx; s.nx = {:#x}u;", parts[0].0);
    root.push_str("  for (;;) {\n    int r;\n");
    for (n, (st, _)) in parts.iter().enumerate().rev() {
        if n == 0 {
            let _ = writeln!(root, "    r = P_{:08x}_0(&s);", addr);
        } else {
            let _ = writeln!(root, "    {}if (s.nx >= {:#x}u) r = P_{:08x}_{}(&s); else", if n == parts.len() - 1 { "" } else { "" }, st, addr, n);
        }
    }
    root.push_str("    if (r) return s.ret;\n  }\n}\n");
    files.push(root);
    // Parts.
    for (n, (_, ls)) in parts.iter().enumerate() {
        let mut f = String::from(ST_TYPE);
        let _ = writeln!(f, "int P_{:08x}_{}(HmSt *s) {{", addr, n);
        f.push_str(&load);
        f.push_str("  switch (s->nx) {\n");
        for e in &entries[n] { let _ = writeln!(f, "  case {:#x}u: goto L_{:08x};", e, e); }
        let _ = writeln!(f, "  default: hm_bad_jump({:#x}u, s->nx);\n  }}", addr);
        for l in ls {
            let mut l = l.to_string();
            for t in goto_targets(&l) {
                if !own[n].contains(&t) {
                    l = l.replace(&format!("goto L_{:08x};", t), &format!("{{ s->nx = {:#x}u; goto L_exit; }}", t));
                }
            }
            l = l.replace("return (u64)eax | ((u64)edx << 32);", "{ s->ret = (u64)eax | ((u64)edx << 32); return 1; }");
            f.push_str(&l);
            f.push('\n');
        }
        if n + 1 < parts.len() {
            let _ = writeln!(f, "  s->nx = {:#x}u;", parts[n + 1].0);
        }
        let _ = writeln!(f, "L_exit:\n {}\n  return 0;\n}}", store);
        files.push(f);
    }
    files
}

/// gzip level 1: IR text is ~4.5x smaller on the card; the build inflates it into `clang -x ir -`.
fn write_gz(path: &str, s: &str) {
    let f = std::fs::File::create(path).unwrap();
    let mut z = flate2::write::GzEncoder::new(std::io::BufWriter::new(f), flate2::Compression::fast());
    std::io::Write::write_all(&mut z, s.as_bytes()).unwrap();
    z.finish().unwrap();
}
