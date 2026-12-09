//! Coverage survey: decode every function, list instruction forms, gaps and oddities.

use crate::image::Image;
use iced_x86::{Code, Decoder, DecoderOptions, FlowControl, Instruction, Mnemonic, OpKind, Register};
use std::collections::{BTreeMap, BTreeSet};
use std::fmt::Write as _;

fn op_sig(i: &Instruction, n: u32) -> String {
    match i.op_kind(n) {
        OpKind::Register => {
            let r = i.op_register(n);
            if r.is_gpr32() { "r32".into() }
            else if r.is_gpr16() { "r16".into() }
            else if r.is_gpr8() { "r8".into() }
            else if r.is_st() { "st".into() }
            else if r.is_xmm() { "xmm".into() }
            else if r.is_mm() { "mm".into() }
            else if r.is_segment_register() { "sreg".into() }
            else { format!("{:?}", r) }
        }
        OpKind::Memory => format!("m{}", i.memory_size().size() * 8),
        OpKind::NearBranch32 | OpKind::NearBranch16 => "rel".into(),
        OpKind::Immediate8 | OpKind::Immediate8to32 | OpKind::Immediate8to16 => "i8".into(),
        OpKind::Immediate16 => "i16".into(),
        OpKind::Immediate32 => "i32".into(),
        k => format!("{:?}", k),
    }
}

pub fn sig(i: &Instruction) -> String {
    let mut s = format!("{:?}", i.mnemonic()).to_lowercase();
    if i.has_rep_prefix() { s = format!("rep {}", s); }
    if i.has_repne_prefix() { s = format!("repne {}", s); }
    if i.has_lock_prefix() { s = format!("lock {}", s); }
    for n in 0..i.op_count() {
        s.push_str(if n == 0 { " " } else { "," });
        s.push_str(&op_sig(i, n));
    }
    s
}

pub fn run(img: &Image, out: &str) {
    std::fs::create_dir_all(out).unwrap();
    let text = img.sections.iter().find(|s| s.name == ".text").unwrap();
    let mut forms: BTreeMap<String, u64> = BTreeMap::new();
    let mut total = 0u64;
    let mut x87 = 0u64;
    let mut seg_over = 0u64;
    let mut bad = 0u64;
    let mut ind_call = 0u64;
    let mut ind_jmp = 0u64;
    let mut call_targets: BTreeSet<u32> = BTreeSet::new();
    let mut ext_jumps = 0u64; // jumps leaving the function (tail calls)
    let mut covered = 0u64;
    let func_starts: BTreeSet<u32> = img.funcs.iter().map(|f| f.addr).collect();
    let mut log = String::new();

    for f in &img.funcs {
        if f.addr < text.addr || f.addr >= text.addr + text.size {
            continue;
        }
        let bytes = img.bytes_at(f.addr, f.size).unwrap();
        covered += f.size as u64;
        let mut dec = Decoder::with_ip(32, bytes, f.addr as u64, DecoderOptions::NONE);
        let mut ins = Instruction::default();
        while dec.can_decode() {
            dec.decode_out(&mut ins);
            total += 1;
            if ins.code() == Code::INVALID {
                bad += 1;
                let _ = writeln!(log, "invalid in {} at {:#x}", f.name, ins.ip());
                continue;
            }
            if ins.segment_prefix() != Register::None {
                seg_over += 1;
                let _ = writeln!(log, "segprefix {:?} in {} at {:#x}", ins.segment_prefix(), f.name, ins.ip());
            }
            let m = ins.mnemonic();
            if format!("{:?}", m).starts_with('F') && m != Mnemonic::Fxsave { x87 += 1; }
            match ins.flow_control() {
                FlowControl::IndirectCall => ind_call += 1,
                FlowControl::IndirectBranch => ind_jmp += 1,
                FlowControl::Call => { call_targets.insert(ins.near_branch32()); }
                FlowControl::UnconditionalBranch | FlowControl::ConditionalBranch => {
                    let t = ins.near_branch32();
                    if t < f.addr || t >= f.addr + f.size {
                        ext_jumps += 1;
                        if !func_starts.contains(&t) && !img.imports.contains_key(&t) {
                            let _ = writeln!(log, "jump out to non-symbol {:#x} from {} at {:#x}", t, f.name, ins.ip());
                        }
                    }
                }
                _ => {}
            }
            *forms.entry(sig(&ins)).or_default() += 1;
        }
    }

    // Call targets that are neither symbols nor imports.
    let mut odd_calls = 0;
    for t in &call_targets {
        if !func_starts.contains(t) && !img.imports.contains_key(t) {
            odd_calls += 1;
            let _ = writeln!(log, "call to non-symbol {:#x}", t);
        }
    }

    // Gaps in .text not covered by symbols (ignoring padding).
    let mut gaps = 0u64;
    let mut cur = text.addr;
    for f in img.funcs.iter().filter(|f| f.addr >= text.addr && f.addr < text.addr + text.size) {
        if f.addr > cur {
            let g = img.bytes_at(cur, f.addr - cur).unwrap();
            if g.iter().any(|&b| b != 0x90 && b != 0x00 && b != 0xcc) && g.len() > 15 {
                gaps += 1;
                let _ = writeln!(log, "gap {:#x}..{:#x} ({} bytes) before {}", cur, f.addr, f.addr - cur, f.name);
            }
        }
        cur = cur.max(f.addr + f.size);
    }

    let mut rep = String::new();
    let _ = writeln!(rep, "functions: {}  imports(plt): {}  got slots: {}  copy relocs: {}",
        img.funcs.len(), img.imports.len(), img.got_imports.len(), img.data_imports.len());
    let _ = writeln!(rep, "text {} bytes, covered by symbols {}", text.size, covered);
    let _ = writeln!(rep, "insns {}  invalid {}  x87 {}  seg-override {}", total, bad, x87, seg_over);
    let _ = writeln!(rep, "indirect calls {}  indirect jumps {}  out-of-function jumps {}  odd call targets {}  gaps {}",
        ind_call, ind_jmp, ext_jumps, odd_calls, gaps);
    let _ = writeln!(rep, "distinct forms {}", forms.len());
    let mut v: Vec<_> = forms.iter().collect();
    v.sort_by(|a, b| b.1.cmp(a.1));
    let mut all = String::new();
    for (k, n) in &v { let _ = writeln!(all, "{:>9} {}", n, k); }
    std::fs::write(format!("{}/forms.txt", out), all).unwrap();
    std::fs::write(format!("{}/log.txt", out), &log).unwrap();
    let mut imp = String::new();
    for (a, n) in &img.imports { let _ = writeln!(imp, "{:#x} {}", a, n); }
    for (a, n) in &img.data_imports { let _ = writeln!(imp, "copy {:#x} {}", a, n); }
    std::fs::write(format!("{}/imports.txt", out), imp).unwrap();
    std::fs::write(format!("{}/report.txt", out), &rep).unwrap();
    print!("{}", rep);
}
