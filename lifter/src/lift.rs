//! i386 -> C lifter.
//!
//! Calling convention of every lifted function (and import thunk):
//!   u64 F_xxxxxxxx(u32 esp, u32 eax, u32 ecx, u32 edx)
//! `esp` points at the (unwritten) return-address slot. Return value = eax | edx << 32.
//! ebx/esi/edi/ebp are callee-saved by the i386 ABI, so callers keep them in C locals.
//! x87 results come back in the thread-local `hm_fret`; `ret N` stores N in `hm_retimm`.
//! Guest pointer == host pointer (guest image lives in the low 4 GB of the host).

use crate::image::{Func, Image};
use iced_x86::{
    ConditionCode, Decoder, DecoderOptions, FlowControl, Instruction, Mnemonic, OpKind, Register,
};
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::fmt::Write as _;

// ---------------------------------------------------------------------------------------------
// Analysis
// ---------------------------------------------------------------------------------------------

pub struct FuncCode {
    pub f: Func,
    pub ins: Vec<Instruction>,
    pub idx: HashMap<u32, usize>,           // addr -> instruction index
    pub leaders: BTreeSet<u32>,             // block starts that need labels
    pub tables: HashMap<u32, Vec<u32>>,     // indirect jmp addr -> targets
    pub depth_in: HashMap<u32, i32>,        // x87 depth at block leaders
    pub ret_depth: i32,                     // x87 depth at `ret` (0 or 1)
    pub ret_imm: u32,
}

pub struct Program<'a> {
    pub img: &'a Image,
    pub funcs: Vec<FuncCode>,
    pub by_addr: HashMap<u32, usize>,
    pub float_imports: BTreeSet<String>,
    pub problems: Vec<String>,
}

/// libstdc++ imports that return a class by hidden pointer and pop it with `ret 4`.
pub(crate) const SRET_IMPORTS: &[&str] = &[
    "_ZNSbIwSt11char_traitsIwESaIwEE5beginEv",
    "_ZNSbIwSt11char_traitsIwESaIwEE3endEv",
    "_ZNKSt15basic_stringbufIwSt11char_traitsIwESaIwEE3strEv",
];

const FLOAT_IMPORTS: &[&str] = &[
    "acosf", "asinf", "atan2", "atan2f", "atanf", "ceil", "ceilf", "cosf", "coshf", "expf",
    "floor", "floorf", "fmod", "fmodf", "frexp", "frexpf", "ldexp", "ldexpf", "log10f", "logf",
    "modff", "powf", "sin", "sinf", "sinhf", "sqrt", "sqrtf", "strtod", "tanf", "tanhf",
];

fn decode_func(img: &Image, f: &Func) -> Vec<Instruction> {
    let bytes = img.bytes_at(f.addr, f.size).unwrap();
    let mut dec = Decoder::with_ip(32, bytes, f.addr as u64, DecoderOptions::NONE);
    let mut v = Vec::new();
    while dec.can_decode() {
        v.push(dec.decode());
    }
    v
}

/// Find jump table targets for an indirect jmp at index `k`.
fn jump_table(img: &Image, f: &Func, ins: &[Instruction], k: usize) -> Option<Vec<u32>> {
    let j = &ins[k];
    // The memory operand that holds the target: on the jmp itself or on the mov feeding it.
    let mem = if j.op0_kind() == OpKind::Memory {
        j.clone()
    } else {
        let r = j.op0_register();
        ins[..k].iter().rev().take(8).find(|p| {
            p.mnemonic() == Mnemonic::Mov && p.op0_kind() == OpKind::Register && p.op0_register() == r
                && p.op1_kind() == OpKind::Memory
        })?.clone()
    };
    let disp = mem.memory_displacement32();
    let base = mem.memory_base();
    let table = if base == Register::None {
        disp
    } else if mem.memory_index() == Register::None {
        disp // [idx*4 precomputed in base + table]
    } else {
        // Table address loaded into the base register earlier: mov base, imm32.
        let at = ins[..k].iter().rev().find(|p| {
            p.op_count() == 2 && p.op0_kind() == OpKind::Register && p.op0_register() == base
                && matches!(p.mnemonic(), Mnemonic::Mov | Mnemonic::Lea)
        })?;
        if at.mnemonic() == Mnemonic::Mov && at.op1_kind() == OpKind::Immediate32 {
            (at.immediate(1) as u32).wrapping_add(disp)
        } else if at.mnemonic() == Mnemonic::Lea && at.memory_base() == Register::None && at.memory_index() == Register::None {
            at.memory_displacement32().wrapping_add(disp)
        } else {
            return None;
        }
    };
    // Bound from the nearest preceding `cmp x, imm`.
    let bound = ins[..k].iter().rev().take(16).find(|p| {
        p.mnemonic() == Mnemonic::Cmp
            && matches!(p.op1_kind(), OpKind::Immediate8to32 | OpKind::Immediate32 | OpKind::Immediate8 | OpKind::Immediate16 | OpKind::Immediate8to16)
    }).map(|p| p.immediate(1) as u32);
    let n = bound.map(|b| b + 1).unwrap_or(1024).min(4096);
    let mut t = Vec::new();
    for i in 0..n {
        let Some(v) = img.read_u32(table.wrapping_add(4 * i)) else { break };
        if v < f.addr || v >= f.addr + f.size {
            if bound.is_some() { return None; }
            break;
        }
        t.push(v);
    }
    (!t.is_empty()).then_some(t)
}

/// Number of x87 values an instruction pops (negative) or pushes (positive).
fn x87_delta(i: &Instruction) -> Option<i32> {
    use Mnemonic::*;
    Some(match i.mnemonic() {
        Fld | Fild | Fld1 | Fldz => 1,
        Fstp | Fistp | Faddp | Fsubp | Fsubrp | Fmulp | Fdivp | Fdivrp | Fucomip | Fcomip => -1,
        Fucompp | Fcompp => -2,
        Fst | Fist | Fxch | Fadd | Fsub | Fsubr | Fmul | Fdiv | Fdivr | Fucomi | Fcomi | Fchs
        | Fabs | Fsqrt | Fprem | Fprem1 | Fcmovb | Fcmove | Fcmovbe | Fcmovu | Fcmovnb | Fcmovne
        | Fcmovnbe | Fcmovnu | Fldcw | Fnstcw | Fnstsw | Frndint => 0,
        _ => return None,
    })
}

/// How many stack slots an x87 instruction reads (st(i) => i+1) before its own push/pop.
fn x87_need(i: &Instruction) -> i32 {
    use Mnemonic::*;
    let mut n = 0i32;
    for k in 0..i.op_count() {
        if i.op_kind(k) == OpKind::Register && i.op_register(k).is_st() {
            n = n.max(i.op_register(k).number() as i32 + 1);
        }
    }
    match i.mnemonic() {
        Fld | Fild | Fld1 | Fldz | Fldcw | Fnstcw | Fnstsw => n,
        Fprem | Fprem1 => 2,
        Fucompp | Fcompp => 2,
        _ => n.max(1),
    }
}

/// Does this x87 instruction read st(0) before pushing? (used after indirect calls)
fn x87_reads_st0_first(i: &Instruction) -> Option<bool> {
    use Mnemonic::*;
    match i.mnemonic() {
        Fld | Fild | Fld1 | Fldz => Some(false),
        m if format!("{:?}", m).starts_with('F') && x87_delta(i).is_some()
            && !matches!(m, Fldcw | Fnstcw | Fnstsw) => Some(true),
        _ => None,
    }
}

impl<'a> Program<'a> {
    pub fn analyze(img: &'a Image) -> Program<'a> {
        let text = img.sections.iter().find(|s| s.name == ".text").unwrap();
        let mut funcs = Vec::new();
        let mut problems = Vec::new();
        for f in &img.funcs {
            if f.addr < text.addr || f.addr >= text.addr + text.size {
                continue;
            }
            let ins = decode_func(img, f);
            let mut idx = HashMap::new();
            for (k, i) in ins.iter().enumerate() {
                idx.insert(i.ip32(), k);
            }
            let mut leaders = BTreeSet::new();
            leaders.insert(f.addr);
            let mut tables = HashMap::new();
            let mut ret_imm = 0;
            for (k, i) in ins.iter().enumerate() {
                match i.flow_control() {
                    FlowControl::UnconditionalBranch | FlowControl::ConditionalBranch => {
                        leaders.insert(i.near_branch32());
                        if let Some(n) = ins.get(k + 1) { leaders.insert(n.ip32()); }
                    }
                    FlowControl::IndirectBranch => {
                        match jump_table(img, f, &ins, k) {
                            Some(t) => {
                                for &a in &t { leaders.insert(a); }
                                tables.insert(i.ip32(), t);
                            }
                            None => problems.push(format!("{}: indirect jmp without table at {:#x}", f.name, i.ip32())),
                        }
                        if let Some(n) = ins.get(k + 1) { leaders.insert(n.ip32()); }
                    }
                    FlowControl::Return => {
                        if i.op_count() == 1 { ret_imm = i.immediate(0) as u32; }
                        if let Some(n) = ins.get(k + 1) { leaders.insert(n.ip32()); }
                    }
                    _ => {}
                }
            }
            // Drop leaders that don't hit an instruction boundary.
            let bad: Vec<u32> = leaders.iter().copied().filter(|a| !idx.contains_key(a)).collect();
            for a in bad {
                leaders.remove(&a);
                problems.push(format!("{}: branch into middle of instruction {:#x}", f.name, a));
            }
            funcs.push(FuncCode {
                f: f.clone(), ins, idx, leaders, tables,
                depth_in: HashMap::new(), ret_depth: 0, ret_imm,
            });
        }
        let by_addr = funcs.iter().enumerate().map(|(k, fc)| (fc.f.addr, k)).collect();
        let float_imports = FLOAT_IMPORTS.iter().map(|s| s.to_string()).collect();
        let mut p = Program { img, funcs, by_addr, float_imports, problems };
        p.x87_fixpoint();
        p
    }

    /// x87 return depth of a direct call target.
    fn callee_ret_depth(&self, t: u32) -> i32 {
        if let Some(&k) = self.by_addr.get(&t) {
            return self.funcs[k].ret_depth;
        }
        if let Some(n) = self.img.imports.get(&t) {
            return self.float_imports.contains(n) as i32;
        }
        0
    }

    fn x87_fixpoint(&mut self) {
        for round in 0..8 {
            let mut changed = false;
            let mut probs = Vec::new();
            for k in 0..self.funcs.len() {
                let (din, rd, pr) = self.x87_func(k);
                let fc = &mut self.funcs[k];
                if rd != fc.ret_depth { changed = true; }
                fc.ret_depth = rd;
                fc.depth_in = din;
                probs.extend(pr);
            }
            if !changed {
                eprintln!("x87 fixpoint after {} rounds", round + 1);
                self.problems.extend(probs);
                return;
            }
        }
        self.problems.push("x87 fixpoint did not converge".into());
    }

    /// Does the code after the call at index `k` consume an x87 value it did not push?
    /// Simulates the stack from depth 0 along the fall-through path, following jumps.
    pub fn call_reads_st0(fc: &FuncCode, k: usize) -> i32 {
        let mut j = k + 1;
        let mut d = 0i32;
        for _ in 0..256 {
            let Some(i) = fc.ins.get(j) else { return 0 };
            if let Some(delta) = x87_delta(i) {
                if x87_need(i) > d { return 1; }
                d += delta;
            }
            match i.flow_control() {
                FlowControl::Next => j += 1,
                FlowControl::UnconditionalBranch => match fc.idx.get(&i.near_branch32()) {
                    Some(&t) => j = t,
                    None => return 0,
                },
                FlowControl::ConditionalBranch => j += 1,
                FlowControl::Return => return (d == 0 && fc.ret_depth == 1) as i32,
                _ => return 0,
            }
        }
        0
    }

    fn x87_func(&self, k: usize) -> (HashMap<u32, i32>, i32, Vec<String>) {
        let fc = &self.funcs[k];
        let mut din: HashMap<u32, i32> = HashMap::new();
        let mut probs = Vec::new();
        let mut ret_depth: Option<i32> = None;
        let mut work = vec![fc.f.addr];
        din.insert(fc.f.addr, 0);
        let mut seen = BTreeSet::new();
        while let Some(start) = work.pop() {
            if !seen.insert(start) { continue; }
            let mut d = din[&start];
            let mut k2 = fc.idx[&start];
            loop {
                let i = &fc.ins[k2];
                let a = i.ip32();
                if a != start && fc.leaders.contains(&a) {
                    Self::merge(&mut din, &mut work, &mut probs, &fc.f.name, a, d);
                    break;
                }
                if let Some(dd) = x87_delta(i) { d += dd; }
                if d < 0 || d > 8 {
                    probs.push(format!("{}: x87 depth {} at {:#x}", fc.f.name, d, a));
                    d = d.clamp(0, 8);
                }
                match i.flow_control() {
                    FlowControl::Call => {
                        if d != 0 { probs.push(format!("{}: call with x87 depth {} at {:#x}", fc.f.name, d, a)); }
                        d += self.callee_ret_depth(i.near_branch32()).max(Self::call_reads_st0(fc, k2));
                    }
                    FlowControl::IndirectCall => {
                        d += Self::call_reads_st0(fc, k2);
                    }
                    FlowControl::UnconditionalBranch => {
                        Self::merge(&mut din, &mut work, &mut probs, &fc.f.name, i.near_branch32(), d);
                        break;
                    }
                    FlowControl::ConditionalBranch => {
                        Self::merge(&mut din, &mut work, &mut probs, &fc.f.name, i.near_branch32(), d);
                    }
                    FlowControl::IndirectBranch => {
                        if let Some(t) = fc.tables.get(&a) {
                            for &x in t { Self::merge(&mut din, &mut work, &mut probs, &fc.f.name, x, d); }
                        }
                        break;
                    }
                    FlowControl::Return => {
                        match ret_depth {
                            None => ret_depth = Some(d),
                            Some(r) if r != d => {
                                if self.funcs[k].ret_depth == r.max(d) {
                                    probs.push(format!("{}: ret depths {} vs {}", fc.f.name, r, d));
                                }
                                ret_depth = Some(r.max(d));
                            }
                            _ => {}
                        }
                        break;
                    }
                    _ => {}
                }
                k2 += 1;
                if k2 >= fc.ins.len() { break; }
            }
        }
        (din, ret_depth.unwrap_or(0).clamp(0, 1), probs)
    }

    fn merge(din: &mut HashMap<u32, i32>, work: &mut Vec<u32>, probs: &mut Vec<String>, name: &str, a: u32, d: i32) {
        match din.get(&a) {
            None => { din.insert(a, d); work.push(a); }
            Some(&o) if o != d => probs.push(format!("{}: x87 depth mismatch at {:#x}: {} vs {}", name, a, o, d)),
            _ => {}
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Stack-slot promotion
// ---------------------------------------------------------------------------------------------

/// The game is built without optimization: every local lives in an [ebp-K] slot, and since guest memory may alias
/// anything, the C compiler has to keep each access as a load/store. A slot nothing else can address becomes a C
/// local instead. Proof per function (None = keep all of its memory):
/// - standard frame (`push ebp; mov ebp, esp` first), ebp/esp never used as values (no lea of the frame, no
///   indexed frame access, no `mov reg, esp`), except `lea esp, [ebp-K]` in the epilogue;
/// - esp tracked exactly through the code (pushes, pops, `sub/add esp, imm`, `ret N` of direct callees); every
///   esp-relative and implicit stack access is placed in the frame;
/// - a slot is always accessed at the same offset and size, overlaps no other access, and (locals) lies above the
///   outgoing-argument area (a callee reads its arguments from there); incoming arguments only
///   when never written (a tail call reads them from memory). Functions with a guest setjmp keep their memory.
/// Result: ebp offset -> (size, is incoming argument).
pub(crate) fn private_slots(p: &Program, fc: &FuncCode) -> Result<(BTreeMap<i32, u32>, Vec<(i32, &'static str)>), &'static str> {
    use iced_x86::{InstructionInfoFactory, OpAccess};
    let ins = &fc.ins;
    let is = |r: Register, x: Register| r != Register::None && r.full_register32() == x;
    if ins.len() < 3 || ins[0].mnemonic() != Mnemonic::Push || ins[0].op0_kind() != OpKind::Register || !is(ins[0].op0_register(), Register::EBP)
        || ins[1].mnemonic() != Mnemonic::Mov || ins[1].op0_kind() != OpKind::Register || !is(ins[1].op0_register(), Register::EBP)
        || ins[1].op1_kind() != OpKind::Register || !is(ins[1].op1_register(), Register::ESP) {
        return Err("no standard frame");
    }
    // callee-saved registers pushed right after the frame is set up
    let saves = ins[2..].iter().take_while(|i| i.mnemonic() == Mnemonic::Push && i.op0_kind() == OpKind::Register
        && [Register::EBX, Register::ESI, Register::EDI].contains(&i.op0_register())).count() as i32;
    struct Acc { off: i32, size: i32, ebp: bool, write: bool }
    let mut acc: Vec<Acc> = Vec::new();
    let mut info = InstructionInfoFactory::new();
    let mut din: HashMap<u32, i32> = HashMap::new();
    let mut work = vec![fc.f.addr];
    din.insert(fc.f.addr, 0);
    let mut seen: BTreeSet<u32> = BTreeSet::new();
    while let Some(start) = work.pop() {
        if !seen.insert(start) { continue; }
        let mut d = din[&start];   // esp - entry esp (entry esp = return address slot; ebp = entry - 4)
        let mut k = *fc.idx.get(&start).ok_or("walk")?;
        loop {
            let i = &ins[k];
            let a = i.ip32();
            if a != start && fc.leaders.contains(&a) {
                match din.get(&a) { None => { din.insert(a, d); work.push(a); } Some(&o) if o != d => return Err("esp differs at a join"), _ => {} }
                break;
            }
            let m = i.mnemonic();
            // ebp/esp as register operands: only the frame idioms
            for n in 0..i.op_count() {
                if i.op_kind(n) != OpKind::Register { continue; }
                let r = i.op_register(n);
                if !is(r, Register::ESP) && !is(r, Register::EBP) { continue; }
                let ok = (k == 0) || (k == 1)
                    || (m == Mnemonic::Mov && n <= 1 && is(i.op0_register(), Register::ESP) && i.op1_kind() == OpKind::Register && is(i.op1_register(), Register::EBP))
                    || (m == Mnemonic::Pop && is(r, Register::EBP))
                    || (matches!(m, Mnemonic::Sub | Mnemonic::Add) && n == 0 && is(r, Register::ESP) && r == Register::ESP
                        && matches!(i.op1_kind(), OpKind::Immediate8to32 | OpKind::Immediate32))
                    || (m == Mnemonic::Lea && n == 0 && r == Register::ESP && is(i.memory_base(), Register::EBP));
                if !ok { return Err("ebp/esp used as a value"); }
            }
            // explicit memory operand
            if (0..i.op_count()).any(|n| i.op_kind(n) == OpKind::Memory) {
                let (b, x) = (i.memory_base(), i.memory_index());
                if is(x, Register::ESP) || is(x, Register::EBP) { return Err("indexed frame access"); }
                let frame = is(b, Register::ESP) || is(b, Register::EBP);
                if frame && x != Register::None { return Err("indexed frame access"); }
                let disp = i.memory_displacement32() as i32;
                if m == Mnemonic::Lea {
                    if frame {   // the frame's address as a value: only the epilogue's lea esp, [ebp-K]
                        if i.op0_register() != Register::ESP || !is(b, Register::EBP) { return Err("frame address taken (lea)"); }
                        d = disp - 4;
                    }
                } else if frame {
                    let size = i.memory_size().size() as i32;
                    if size == 0 { return Err("unsized frame access"); }
                    let write = info.info(i).used_memory().iter().any(|u| is(u.base(), b) && !matches!(u.access(), OpAccess::Read | OpAccess::NoMemAccess | OpAccess::CondRead));
                    let off = if is(b, Register::EBP) { disp } else { d + disp + 4 };
                    acc.push(Acc { off, size, ebp: is(b, Register::EBP), write });
                }
            }
            // implicit stack effects
            if matches!(m, Mnemonic::Push | Mnemonic::Pop) && i.stack_pointer_increment().abs() != 4 { return Err("other stack instruction"); }
            match m {
                Mnemonic::Push => { d -= 4; acc.push(Acc { off: d + 4, size: 4, ebp: false, write: true }); }
                Mnemonic::Pop => { acc.push(Acc { off: d + 4, size: 4, ebp: false, write: false }); d += 4; }
                Mnemonic::Leave => { acc.push(Acc { off: 0, size: 4, ebp: false, write: false }); d = 0; }
                Mnemonic::Sub if i.op0_kind() == OpKind::Register && i.op0_register() == Register::ESP => d -= i.immediate(1) as i32,
                Mnemonic::Add if i.op0_kind() == OpKind::Register && i.op0_register() == Register::ESP => d += i.immediate(1) as i32,
                Mnemonic::Call | Mnemonic::Ret | Mnemonic::Jmp | Mnemonic::Nop => {}
                _ if i.stack_pointer_increment() != 0 => return Err("other stack instruction"),   // pushad, enter, pushfd, ...
                _ => {}
            }
            match i.flow_control() {
                FlowControl::Call => {
                    let t = i.near_branch32();
                    if let Some(n) = p.img.imports.get(&t) {
                        if n == "_setjmp" || n == "setjmp" { return Err("setjmp"); }
                        if SRET_IMPORTS.contains(&n.as_str()) { d += 4; }
                    } else if let Some(&c) = p.by_addr.get(&t) { d += p.funcs[c].ret_imm as i32; }
                }
                // an indirect callee that pops a hidden return pointer (`ret 4`) is followed by GCC's `sub esp, 4`
                FlowControl::IndirectCall => {
                    if let Some(n) = ins.get(k + 1) {
                        if n.mnemonic() == Mnemonic::Sub && n.op0_kind() == OpKind::Register && n.op0_register() == Register::ESP
                            && matches!(n.op1_kind(), OpKind::Immediate8to32 | OpKind::Immediate32) && n.immediate(1) == 4 { d += 4; }
                    }
                }
                FlowControl::UnconditionalBranch => {
                    let t = i.near_branch32();
                    if fc.idx.contains_key(&t) {
                        match din.get(&t) { None => { din.insert(t, d); work.push(t); } Some(&o) if o != d => return Err("esp differs at a join"), _ => {} }
                    }
                    break;
                }
                FlowControl::ConditionalBranch => {
                    let t = i.near_branch32();
                    match din.get(&t) { None => { din.insert(t, d); work.push(t); } Some(&o) if o != d => return Err("esp differs at a join"), _ => {} }
                }
                FlowControl::IndirectBranch => {
                    for &t in fc.tables.get(&a).ok_or("jump table")? {
                        match din.get(&t) { None => { din.insert(t, d); work.push(t); } Some(&o) if o != d => return Err("esp differs at a join"), _ => {} }
                    }
                    break;
                }
                FlowControl::Return | FlowControl::Interrupt | FlowControl::Exception => break,
                _ => {}
            }
            k += 1;
            if k >= ins.len() { break; }
        }
    }
    // outgoing-argument area: esp-relative and implicit accesses below the saved registers
    let bound = acc.iter().filter(|a| !a.ebp && a.off < -4 * saves).map(|a| a.off + a.size).max().unwrap_or(i32::MIN);
    let mut slots: BTreeMap<i32, u32> = BTreeMap::new();
    let mut bad: BTreeSet<i32> = BTreeSet::new();
    for a in acc.iter().filter(|a| a.ebp) {
        match slots.get(&a.off) { Some(&s) if s as i32 != a.size => { bad.insert(a.off); } _ => { slots.insert(a.off, a.size as u32); } }
    }
    let mut why: Vec<(i32, &'static str)> = Vec::new();   // slots kept in memory, and why
    // indexes (huge functions have thousands of slots and accesses)
    let written: BTreeSet<i32> = acc.iter().filter(|a| a.ebp && a.write).map(|a| a.off).collect();
    let mut by_off: BTreeMap<i32, Vec<(i32, bool)>> = BTreeMap::new();   // start -> (size, ebp)
    for a in &acc { by_off.entry(a.off).or_default().push((a.size, a.ebp)); }
    let max_size = acc.iter().map(|a| a.size).max().unwrap_or(0);
    slots.retain(|&off, &mut size| {
        let size = size as i32;
        let overlaps = || by_off.range(off - max_size + 1..off + size).any(|(&o, v)| v.iter().any(|&(s, e)|
            !(e && o == off && s == size) && o < off + size && off < o + s));
        let r = if bad.contains(&off) { Some("slot: mixed sizes") }
            else if off < 8 && off + size > 0 { Some("slot: saved ebp / return address") }
            else if off < 0 && off < bound { Some("slot: in the outgoing-argument area") }
            else if off >= 8 && written.contains(&off) { Some("slot: written argument") }
            else if overlaps() { Some("slot: overlaps another access") }
            else { None };
        if let Some(r) = r { why.push((off, r)); }
        r.is_none()
    });
    Ok((slots, why))
}

/// Replace the private slots' `L<w>((ebp+K))` accesses in a function body with C locals; returns their declarations
/// (incoming arguments loaded at entry, where `esp` is still the entry value).
fn promote_slots(body: &mut String, slots: &BTreeMap<i32, u32>, stats: &mut BTreeMap<&'static str, (u64, u64)>) -> String {
    let mut decl = String::new();
    for (&off, &size) in slots {
        let kinds: &[(&str, &str)] = match size { 1 => &[("8", "u8")], 2 => &[("16", "u16")], 4 => &[("32", "u32"), ("F32", "float")], 8 => &[("64", "u64"), ("F64", "double")], _ => &[] };
        let used: Vec<&(&str, &str)> = kinds.iter().filter(|(w, _)| body.contains(&format!("L{}((ebp+{:#x}u))", w, off as u32))).collect();
        if used.len() != 1 {   // never accessed as such, or as int and float
            if used.len() > 1 {
                let n: usize = used.iter().map(|(w, _)| body.matches(&format!("L{}((ebp+{:#x}u))", w, off as u32)).count()).sum();
                let e = stats.entry("slot: int and float").or_default(); e.0 += 1; e.1 += n as u64;
            }
            continue;
        }
        let (w, ty) = *used[0];
        let name = if off < 0 { format!("S_m{:x}", -off) } else { format!("S_p{:x}", off) };
        let e = stats.entry("promoted").or_default(); e.0 += 1; e.1 += body.matches(&format!("L{}((ebp+{:#x}u))", w, off as u32)).count() as u64;
        *body = body.replace(&format!("L{}((ebp+{:#x}u))", w, off as u32), &name);
        let init = if off >= 8 { format!("L{}(esp + {:#x}u)", w, off - 4) } else { "0".to_string() };
        let _ = writeln!(decl, "  {} {} = {};", ty, name, init);
    }
    decl
}

// ---------------------------------------------------------------------------------------------
// Emission
// ---------------------------------------------------------------------------------------------

#[derive(Clone, Copy, PartialEq, Debug)]
pub(crate) enum FK { Sub, Add, Logic, Sbb, Adc, Fcmp, Sahf, Bt, Mulov }

const FK_NAMES: [&str; 9] = ["HM_SUB", "HM_ADD", "HM_LOGIC", "HM_SBB", "HM_ADC", "HM_FCMP", "HM_SAHF", "HM_BT", "HM_MULOV"];

fn fk_name(k: FK) -> &'static str {
    FK_NAMES[k as usize]
}

/// Whole-word search for a C identifier.
fn has_ident(s: &str, name: &str) -> bool {
    let b = s.as_bytes();
    let is_id = |c: u8| c.is_ascii_alphanumeric() || c == b'_';
    let mut from = 0;
    while let Some(p) = s[from..].find(name) {
        let st = from + p;
        let en = st + name.len();
        if (st == 0 || !is_id(b[st - 1])) && (en >= b.len() || !is_id(b[en])) {
            return true;
        }
        from = en;
    }
    false
}

/// Remove `fk = ...;`, `fa = ...;` etc. (flag stores) from emitted code of one instruction.
fn strip_flag_stores(s: &str) -> String {
    const NAMES: [&str; 7] = ["fk = ", "fa = ", "fb = ", "fr = ", "fc = ", "fda = ", "fdb = "];
    let b = s.as_bytes();
    let mut out = String::with_capacity(s.len());
    let mut i = 0;
    while i < s.len() {
        let boundary = i == 0 || !(b[i - 1].is_ascii_alphanumeric() || b[i - 1] == b'_');
        if boundary {
            if let Some(n) = NAMES.iter().find(|n| s[i..].starts_with(*n)) {
                if let Some(semi) = s[i + n.len()..].find(';') {
                    i += n.len() + semi + 1;
                    if s[i..].starts_with(' ') { i += 1; }
                    continue;
                }
            }
        }
        let ch = s[i..].chars().next().unwrap();
        out.push(ch);
        i += ch.len_utf8();
    }
    // Drop lines left empty.
    out.lines().filter(|l| !l.trim().is_empty()).map(|l| format!("{}\n", l)).collect()
}

#[derive(Clone, Copy, PartialEq)]
enum FE { None, Use, Def, UseDef, Kill }

fn flag_effect(i: &Instruction) -> FE {
    use Mnemonic as M;
    if i.flow_control() == FlowControl::ConditionalBranch { return FE::Use; }
    match i.mnemonic() {
        M::Add | M::Sub | M::Cmp | M::And | M::Or | M::Xor | M::Test | M::Neg | M::Imul | M::Mul | M::Bsr | M::Bt
        | M::Xadd | M::Cmpxchg | M::Sahf | M::Fucomi | M::Fucomip | M::Fcomi | M::Fcomip => FE::Def,
        M::Shl | M::Shr | M::Sar => if i.op1_kind() == OpKind::Immediate8 { FE::Def } else { FE::UseDef },
        M::Shld | M::Shrd | M::Scasb | M::Cmpsb | M::Adc | M::Sbb => FE::UseDef,
        M::Call | M::Div | M::Idiv => FE::Kill,
        M::Setb | M::Setae | M::Sete | M::Setne | M::Setbe | M::Seta | M::Sets | M::Setns | M::Setp | M::Setnp
        | M::Setl | M::Setge | M::Setle | M::Setg | M::Seto | M::Setno
        | M::Cmovb | M::Cmovae | M::Cmove | M::Cmovne | M::Cmovbe | M::Cmova | M::Cmovs | M::Cmovns | M::Cmovp
        | M::Cmovnp | M::Cmovl | M::Cmovge | M::Cmovle | M::Cmovg | M::Cmovo | M::Cmovno
        | M::Fcmovb | M::Fcmove | M::Fcmovbe | M::Fcmovu | M::Fcmovnb | M::Fcmovne | M::Fcmovnbe | M::Fcmovnu => FE::Use,
        _ => FE::None,
    }
}

/// Indices of instructions whose flag stores are never read (backward liveness over the CFG).
pub(crate) fn flag_dead_defs(fc: &FuncCode) -> std::collections::HashSet<usize> {
    // Blocks: [start index, end index) for reachable leaders.
    let starts: Vec<usize> = fc.leaders.iter().filter_map(|a| fc.idx.get(a).copied()).collect();
    let mut blocks: Vec<(usize, usize)> = Vec::new();
    for (n, &s) in starts.iter().enumerate() {
        let e = starts.get(n + 1).copied().unwrap_or(fc.ins.len());
        blocks.push((s, e));
    }
    let bidx: HashMap<u32, usize> = blocks.iter().enumerate().map(|(n, &(s, _))| (fc.ins[s].ip32(), n)).collect();
    let succ: Vec<Vec<usize>> = blocks.iter().enumerate().map(|(n, &(_, e))| {
        let last = &fc.ins[e - 1];
        let mut v = Vec::new();
        let fall = |v: &mut Vec<usize>| if n + 1 < blocks.len() { v.push(n + 1) };
        match last.flow_control() {
            FlowControl::UnconditionalBranch => { if let Some(&t) = bidx.get(&last.near_branch32()) { v.push(t); } }
            FlowControl::ConditionalBranch => { if let Some(&t) = bidx.get(&last.near_branch32()) { v.push(t); } fall(&mut v); }
            FlowControl::IndirectBranch => {
                if let Some(t) = fc.tables.get(&last.ip32()) { for a in t { if let Some(&b) = bidx.get(a) { v.push(b); } } }
            }
            FlowControl::Return => {}
            _ => fall(&mut v),
        }
        v
    }).collect();
    let effs: Vec<FE> = fc.ins.iter().map(flag_effect).collect();
    let block_in = |n: usize, mut live: bool| -> bool {
        let (s, e) = blocks[n];
        for k in (s..e).rev() {
            match effs[k] {
                FE::Use | FE::UseDef => live = true,
                FE::Def | FE::Kill => live = false,
                FE::None => {}
            }
        }
        live
    };
    let mut live_in = vec![false; blocks.len()];
    loop {
        let mut changed = false;
        for n in (0..blocks.len()).rev() {
            let out = succ[n].iter().any(|&s| live_in[s]);
            let li = block_in(n, out);
            if li != live_in[n] { live_in[n] = li; changed = true; }
        }
        if !changed { break; }
    }
    let mut dead = std::collections::HashSet::new();
    for (n, &(s, e)) in blocks.iter().enumerate() {
        let mut live = succ[n].iter().any(|&x| live_in[x]);
        for k in (s..e).rev() {
            match effs[k] {
                FE::Use => live = true,
                FE::UseDef => { if !live { dead.insert(k); } live = true; }
                FE::Def => { if !live { dead.insert(k); } live = false; }
                FE::Kill => live = false,
                FE::None => {}
            }
        }
    }
    dead
}

pub struct Emitter<'p, 'a> {
    p: &'p Program<'a>,
    out: String,
    flag: Option<(FK, u32)>, // static flag def in current block (kind, size bits)
    depth: i32,
    unimpl: BTreeMap<String, u32>,
    pub calls: BTreeSet<String>, // functions/imports referenced from this unit
    pub slot_stats: BTreeMap<&'static str, (u64, u64)>, // stack-slot promotion: reason -> (functions or slots, frame accesses)
}

fn reg32(r: Register) -> &'static str {
    match r.full_register32() {
        Register::EAX => "eax", Register::ECX => "ecx", Register::EDX => "edx", Register::EBX => "ebx",
        Register::ESP => "esp", Register::EBP => "ebp", Register::ESI => "esi", Register::EDI => "edi",
        _ => "BADREG",
    }
}

fn sty(bits: u32) -> &'static str {
    match bits { 8 => "u8", 16 => "u16", _ => "u32" }
}
fn ssty(bits: u32) -> &'static str {
    match bits { 8 => "s8", 16 => "s16", _ => "s32" }
}

impl<'p, 'a> Emitter<'p, 'a> {
    pub fn new(p: &'p Program<'a>) -> Self {
        Emitter { p, out: String::new(), flag: None, depth: 0, unimpl: BTreeMap::new(), calls: BTreeSet::new(), slot_stats: BTreeMap::new() }
    }

    pub fn take(&mut self) -> String { std::mem::take(&mut self.out) }
    pub fn unimpl(&self) -> &BTreeMap<String, u32> { &self.unimpl }

    fn l(&mut self, s: &str) {
        self.out.push_str("  ");
        self.out.push_str(s);
        self.out.push('\n');
    }

    fn addr(i: &Instruction) -> String {
        let mut parts = Vec::new();
        if i.memory_base() != Register::None { parts.push(reg32(i.memory_base()).to_string()); }
        if i.memory_index() != Register::None {
            let s = i.memory_index_scale();
            parts.push(if s == 1 { reg32(i.memory_index()).to_string() } else { format!("{}*{}", reg32(i.memory_index()), s) });
        }
        let d = i.memory_displacement32();
        if d != 0 || parts.is_empty() { parts.push(format!("{:#x}u", d)); }
        if parts.len() == 1 { parts.pop().unwrap() } else { format!("({})", parts.join("+")) }
    }

    fn opbits(i: &Instruction, n: u32) -> u32 {
        match i.op_kind(n) {
            OpKind::Register => {
                let r = i.op_register(n);
                if r.is_gpr8() { 8 } else if r.is_gpr16() { 16 } else { 32 }
            }
            OpKind::Memory => (i.memory_size().size() * 8) as u32,
            OpKind::Immediate8 => 8,
            OpKind::Immediate16 | OpKind::Immediate8to16 => 16,
            _ => 32,
        }
    }

    /// Read operand n as a C expression of width `bits` (zero-extended u32 value).
    fn rd(&self, i: &Instruction, n: u32) -> String {
        match i.op_kind(n) {
            OpKind::Register => {
                let r = i.op_register(n);
                let f = reg32(r);
                if r.is_gpr32() { f.to_string() }
                else if r.is_gpr16() { format!("(u16){}", f) }
                else if matches!(r, Register::AH | Register::CH | Register::DH | Register::BH) { format!("(u8)({}>>8)", f) }
                else { format!("(u8){}", f) }
            }
            OpKind::Memory => {
                let b = (i.memory_size().size() * 8) as u32;
                format!("L{}({})", b, Self::addr(i))
            }
            OpKind::Immediate8 => format!("{:#x}u", i.immediate(n) as u8),
            OpKind::Immediate16 | OpKind::Immediate8to16 => format!("{:#x}u", i.immediate(n) as u16),
            _ => format!("{:#x}u", i.immediate(n) as u32),
        }
    }

    fn wr(&mut self, i: &Instruction, n: u32, v: &str) {
        match i.op_kind(n) {
            OpKind::Register => {
                let r = i.op_register(n);
                let f = reg32(r);
                let s = if r.is_gpr32() { format!("{} = {};", f, v) }
                else if r.is_gpr16() { format!("{0} = ({0} & 0xffff0000u) | (u16)({1});", f, v) }
                else if matches!(r, Register::AH | Register::CH | Register::DH | Register::BH) {
                    format!("{0} = ({0} & 0xffff00ffu) | ((u32)(u8)({1}) << 8);", f, v)
                } else { format!("{0} = ({0} & 0xffffff00u) | (u8)({1});", f, v) };
                self.l(&s);
            }
            OpKind::Memory => {
                let b = (i.memory_size().size() * 8) as u32;
                let s = format!("L{}({}) = ({})({});", b, Self::addr(i), sty(b), v);
                self.l(&s);
            }
            _ => self.l("hm_bad_write();"),
        }
    }

    fn setflags(&mut self, k: FK, bits: u32, a: &str, b: &str, r: &str) {
        let s = format!("fk = {}|{}; fa = {}; fb = {}; fr = {};", fk_name(k), bits, a, b, r);
        self.l(&s);
        self.flag = Some((k, bits));
    }

    /// C condition for an x86 condition code, using the static flag def if known.
    fn cond(&self, cc: ConditionCode) -> String {
        use ConditionCode as C;
        let Some((k, bits)) = self.flag else {
            return format!("hm_cond(fk, {}, fa, fb, fr, fc, fda, fdb)", cc as u32);
        };
        let u = sty(bits);
        let s = ssty(bits);
        let sf = format!("(({})fr < 0)", s);
        let zf = format!("(({})fr == 0)", u);
        let pf = "(!__builtin_parity((u8)fr))".to_string();
        let neg = |x: String| format!("!{}", x);
        match k {
            FK::Sub => {
                let of = format!("((({u})((fa ^ fb) & (fa ^ fr)) >> {}) & 1)", bits - 1);
                match cc {
                    C::e => format!("(({u})fa == ({u})fb)"), C::ne => format!("(({u})fa != ({u})fb)"),
                    C::b => format!("(({u})fa < ({u})fb)"), C::ae => format!("(({u})fa >= ({u})fb)"),
                    C::be => format!("(({u})fa <= ({u})fb)"), C::a => format!("(({u})fa > ({u})fb)"),
                    C::l => format!("(({s})fa < ({s})fb)"), C::ge => format!("(({s})fa >= ({s})fb)"),
                    C::le => format!("(({s})fa <= ({s})fb)"), C::g => format!("(({s})fa > ({s})fb)"),
                    C::s => sf, C::ns => neg(sf), C::p => pf.clone(), C::np => neg(pf),
                    C::o => of, C::no => neg(of),
                    _ => "0".into(),
                }
            }
            FK::Logic => match cc {
                C::e => zf, C::ne => neg(zf), C::b | C::o => "0".into(), C::ae | C::no => "1".into(),
                C::be => zf, C::a => neg(zf), C::s | C::l => sf, C::ns | C::ge => neg(sf),
                C::le => format!("({} || {})", zf, sf), C::g => format!("!({} || {})", zf, sf),
                C::p => pf.clone(), C::np => neg(pf),
                _ => "0".into(),
            },
            FK::Fcmp => match cc {
                C::a => "(fda > fdb)".into(), C::ae => "(fda >= fdb)".into(),
                C::b => "!(fda >= fdb)".into(), C::be => "!(fda > fdb)".into(),
                C::e => "(fda == fdb || __builtin_isunordered(fda, fdb))".into(),
                C::ne => "!(fda == fdb || __builtin_isunordered(fda, fdb))".into(),
                C::p => "__builtin_isunordered(fda, fdb)".into(),
                C::np => "!__builtin_isunordered(fda, fdb)".into(),
                _ => format!("hm_cond(fk, {}, fa, fb, fr, fc, fda, fdb)", cc as u32),
            },
            _ => format!("hm_cond(fk, {}, fa, fb, fr, fc, fda, fdb)", cc as u32),
        }
    }

    fn st(&self, r: Register) -> String {
        let n = r.number() as i32; // st(n)
        format!("F{}", self.depth - 1 - n)
    }

    fn fcc(m: Mnemonic) -> ConditionCode {
        use ConditionCode as C;
        match m {
            Mnemonic::Fcmovb => C::b, Mnemonic::Fcmove => C::e, Mnemonic::Fcmovbe => C::be, Mnemonic::Fcmovu => C::p,
            Mnemonic::Fcmovnb => C::ae, Mnemonic::Fcmovne => C::ne, Mnemonic::Fcmovnbe => C::a, _ => C::np,
        }
    }

    /// `mov reg, dword ptr [esp]; ret` at `t` (i686 PIC thunk): which register it loads.
    fn pc_thunk_reg(&self, t: u32) -> Option<&'static str> {
        let b = self.p.img.bytes_at(t, 4)?;
        if b.len() == 4 && b[0] == 0x8b && b[2] == 0x24 && b[3] == 0xc3 && (b[1] & 0xc7) == 0x04 {
            return Some(["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"][((b[1] >> 3) & 7) as usize]);
        }
        None
    }

    fn call_target(&mut self, t: u32) -> (String, i32, Option<u32>) {
        if let Some(&k) = self.p.by_addr.get(&t) {
            let fc = &self.p.funcs[k];
            let n = format!("F_{:08x}", t);
            self.calls.insert(n.clone());
            return (n, fc.ret_depth, Some(fc.ret_imm));
        }
        if let Some(n) = self.p.img.imports.get(&t) {
            let n2 = format!("I_{}", n);
            self.calls.insert(n2.clone());
            // Imports returning a class by hidden pointer pop it (`ret 4`).
            let imm = if SRET_IMPORTS.contains(&n.as_str()) { 4 } else { 0 };
            return (n2, self.p.float_imports.contains(n) as i32, Some(imm));
        }
        (format!("hm_unknown_call_{:08x}", t), 0, Some(0))
    }

    fn after_call(&mut self, rd: i32, imm: Option<u32>) {
        match imm {
            Some(0) => {}
            // hm_retimm is only non-zero between a `ret N` and its caller: consume and clear it, or a later
            // indirect call through a plain-`ret` callee would add a stale value to esp.
            Some(n) => { let s = format!("esp += {}; hm_retimm = 0;", n); self.l(&s); }
            None => self.l("esp += hm_retimm; hm_retimm = 0;"),
        }
        if rd == 1 {
            let s = format!("F{} = hm_fret;", self.depth);
            self.l(&s);
            self.depth += 1;
        }
        self.flag = None;
    }

    pub fn emit_func(&mut self, fc: &FuncCode) {
        let mut head = format!("/* {} */\nu64 F_{:08x}(u32 esp, u32 eax, u32 ecx, u32 edx) {{\n", fc.f.name, fc.f.addr);
        // HMLIFT_TRACE=addr,addr (hex): debug builds log entry into these functions (runtime hm_trace_fn)
        if let Some(t) = std::env::var_os("HMLIFT_TRACE") {
            let want = format!("{:x}", fc.f.addr);
            if t.to_string_lossy().split(',').any(|s| s.trim().trim_start_matches("0x").trim_start_matches('0') == want.trim_start_matches('0')) {
                let _ = writeln!(head, "  hm_trace_fn(0x{:08x}u, esp);", fc.f.addr);
            }
        }
        let dead = if std::env::var_os("HMLIFT_NO_FLAGOPT").is_some() { Default::default() } else { flag_dead_defs(fc) };
        let outer = std::mem::take(&mut self.out);
        let mut reachable = true;
        for (k, i) in fc.ins.iter().enumerate() {
            let a = i.ip32();
            if fc.leaders.contains(&a) {
                self.flag = None;
                match fc.depth_in.get(&a) {
                    Some(&d) => { self.depth = d; reachable = true; }
                    None => { reachable = false; }
                }
                if reachable {
                    let _ = writeln!(self.out, "L_{:08x}:", a);
                }
            }
            if !reachable {
                continue; // dead code (e.g. landing pads); never entered
            }
            let at = self.out.len();
            self.insn(fc, k, i);
            if dead.contains(&k) {
                let s = strip_flag_stores(&self.out[at..]);
                self.out.truncate(at);
                self.out.push_str(&s);
            }
        }
        let s = format!("hm_fell_off({:#x}u);", fc.f.addr);
        self.l(&s);
        self.l("return 0;");
        let mut body = std::mem::replace(&mut self.out, outer);
        // HMLIFT_NO_SLOTS: lifter A/B switch (all frame slots stay in guest memory). Huge functions are split into
        // parts by gen.rs and keep their memory.
        let frame_refs = |b: &str, off: Option<i32>| -> u64 {
            ["8", "16", "32", "64", "F32", "F64"].iter().map(|w| match off {
                Some(o) => b.matches(&format!("L{}((ebp+{:#x}u))", w, o as u32)).count(),
                None => b.matches(&format!("L{}((ebp+0x", w)).count(),
            }).sum::<usize>() as u64
        };
        let slot_decl = if std::env::var_os("HMLIFT_NO_SLOTS").is_some() || body.matches('\n').count() > 20000 {
            let e = self.slot_stats.entry("function: no promotion (switch or split)").or_default(); e.0 += 1; e.1 += frame_refs(&body, None);
            String::new()
        } else {
            match private_slots(self.p, fc) {
                Ok((s, why)) => {
                    for (off, r) in why {
                        let e = self.slot_stats.entry(r).or_default(); e.0 += 1; e.1 += frame_refs(&body, Some(off));
                    }
                    promote_slots(&mut body, &s, &mut self.slot_stats)
                }
                Err(r) => {
                    let n = frame_refs(&body, None);
                    if n > 0 { let e = self.slot_stats.entry(r).or_default(); e.0 += 1; e.1 += n; }
                    String::new()
                }
            }
        };
        self.out.push_str(&head);
        // Declare only the locals the body uses.
        let used = |n: &str| has_ident(&body, n);
        let decl = |ty: &str, init: &str, names: &[&str]| -> Option<String> {
            let v: Vec<String> = names.iter().filter(|n| used(n)).map(|n| format!("{} = {}", n, init)).collect();
            (!v.is_empty()).then(|| format!("  {} {};\n", ty, v.join(", ")))
        };
        for d in [
            decl("u32", "0", &["ebx", "esi", "edi", "ebp"]),
            decl("u32", "0", &["fk", "fa", "fb", "fr", "fc"]),
            decl("double", "0", &["fda", "fdb", "F0", "F1", "F2", "F3", "F4", "F5", "F6", "F7"]),
            decl("u64", "0", &["X0", "X1", "X2", "X3", "X4", "X5", "X6", "X7"]),
        ].into_iter().flatten() {
            self.out.push_str(&d);
        }
        self.out.push_str(&slot_decl);
        self.out.push_str(&body);
        self.out.push_str("}\n\n");
    }

    fn insn(&mut self, fc: &FuncCode, k: usize, i: &Instruction) {
        use Mnemonic as M;
        let a = i.ip32();
        let m = i.mnemonic();
        let bits = if i.op_count() > 0 { Self::opbits(i, 0) } else { 32 };
        let u = sty(bits);
        match m {
            M::Nop => {}
            M::Mov => { let v = self.rd(i, 1); self.wr(i, 0, &v); }
            M::Movzx => { let v = self.rd(i, 1); self.wr(i, 0, &v); }
            M::Movsx => {
                let sb = Self::opbits(i, 1);
                let v = format!("(u32)(s32)({})({})", ssty(sb), self.rd(i, 1));
                self.wr(i, 0, &v);
            }
            M::Lea => { let v = Self::addr(i); let v = format!("(u32){}", v); self.wr(i, 0, &v); }
            M::Push => { let v = self.rd(i, 0); let s = format!("esp -= 4; L32(esp) = {};", v); self.l(&s); }
            M::Pop => { self.l("{ u32 t_ = L32(esp); esp += 4;"); self.wr(i, 0, "t_"); self.l("}"); }
            M::Leave => self.l("esp = ebp; ebp = L32(esp); esp += 4;"),
            M::Add | M::Sub | M::Cmp | M::And | M::Or | M::Xor | M::Test => {
                let x = self.rd(i, 0);
                let y = self.rd(i, 1);
                let (op, kind) = match m {
                    M::Add => ("+", FK::Add), M::Sub | M::Cmp => ("-", FK::Sub),
                    M::And | M::Test => ("&", FK::Logic), M::Or => ("|", FK::Logic), _ => ("^", FK::Logic),
                };
                // xor r,r / sub r,r
                let same = i.op0_kind() == OpKind::Register && i.op1_kind() == OpKind::Register && i.op0_register() == i.op1_register();
                let r = if same && matches!(m, M::Xor | M::Sub) { "0".to_string() } else { format!("({})({} {} {})", u, x, op, y) };
                if matches!(m, M::Cmp | M::Test) {
                    self.setflags(kind, bits, &x, &y, &r);
                } else {
                    let s = format!("{{ u32 a_ = {}, b_ = {}, r_ = {};", x, y, r);
                    self.l(&s);
                    self.wr(i, 0, "r_");
                    self.setflags(kind, bits, "a_", "b_", "r_");
                    self.l("}");
                }
            }
            M::Adc | M::Sbb => {
                let x = self.rd(i, 0);
                let y = self.rd(i, 1);
                let cf = self.cond(ConditionCode::b);
                let (op, kind) = if m == M::Adc { ("+", FK::Adc) } else { ("-", FK::Sbb) };
                let s = format!("{{ u32 c_ = {}, a_ = {}, b_ = {}, r_ = ({})(a_ {} b_ {} c_);", cf, x, y, u, op, op);
                self.l(&s);
                self.wr(i, 0, "r_");
                self.setflags(kind, bits, "a_", "b_", "r_");
                self.l("fc = c_; }");
            }
            M::Neg => {
                let x = self.rd(i, 0);
                let s = format!("{{ u32 b_ = {}, r_ = ({})(0u - b_);", x, u);
                self.l(&s);
                self.wr(i, 0, "r_");
                self.setflags(FK::Sub, bits, "0", "b_", "r_");
                self.l("}");
            }
            M::Not => { let x = self.rd(i, 0); let v = format!("~{}", x); self.wr(i, 0, &v); }
            M::Shl | M::Shr | M::Sar | M::Rol | M::Ror => {
                let x = self.rd(i, 0);
                let n = format!("({} & 31)", self.rd(i, 1));
                let e = match m {
                    M::Shl => format!("({})(a_ << n_)", u),
                    M::Shr => format!("({})(a_ >> n_)", u),
                    M::Sar => format!("({})(u32)((s32)({})a_ >> n_)", u, ssty(bits)),
                    M::Rol => format!("({})((a_ << n_) | (a_ >> (({} - n_) & {})))", u, bits, bits - 1),
                    _ => format!("({})((a_ >> n_) | (a_ << (({} - n_) & {})))", u, bits, bits - 1),
                };
                if bits != 32 && matches!(m, M::Rol | M::Ror) && i.op1_kind() != OpKind::Immediate8 {
                    self.unimpl.entry("rot16 by reg".into()).and_modify(|c| *c += 1).or_insert(1);
                }
                let s = format!("{{ u32 a_ = {}, n_ = {}; u32 r_ = {};", x, n, e);
                self.l(&s);
                self.wr(i, 0, "r_");
                if matches!(m, M::Shl | M::Shr | M::Sar) {
                    // Count 0 leaves flags alone; CF is not modeled (unused by this binary).
                    self.l("if (n_) { fk = HM_LOGIC|32; fr = r_; }");
                    self.flag = if i.op1_kind() == OpKind::Immediate8 { Some((FK::Logic, bits)) } else { None };
                    if self.flag.is_some() {
                        let s2 = format!("fk = HM_LOGIC|{}; fr = r_;", bits);
                        self.l(&s2);
                    }
                }
                self.l("}");
            }
            M::Shld | M::Shrd => {
                let x = self.rd(i, 0);
                let y = self.rd(i, 1);
                let n = format!("({} & 31)", self.rd(i, 2));
                let e = if m == M::Shld { "n_ ? (a_ << n_) | (b_ >> (32 - n_)) : a_" } else { "n_ ? (a_ >> n_) | (b_ << (32 - n_)) : a_" };
                if bits != 32 { self.unimpl.entry("shxd16".into()).and_modify(|c| *c += 1).or_insert(1); }
                let s = format!("{{ u32 a_ = {}, b_ = {}, n_ = {}; u32 r_ = {};", x, y, n, e);
                self.l(&s);
                self.wr(i, 0, "r_");
                self.l("if (n_) { fk = HM_LOGIC|32; fr = r_; } }");
                self.flag = None;
            }
            M::Imul => {
                match i.op_count() {
                    1 => {
                        let x = self.rd(i, 0);
                        if bits != 32 { self.unimpl.entry("imul1 narrow".into()).and_modify(|c| *c += 1).or_insert(1); }
                        let s = format!("{{ s64 p_ = (s64)(s32)eax * (s64)(s32){}; eax = (u32)p_; edx = (u32)((u64)p_ >> 32); fk = HM_MULOV|32; fr = (p_ != (s32)p_); }}", x);
                        self.l(&s);
                    }
                    _ => {
                        let (x, y) = if i.op_count() == 2 { (self.rd(i, 0), self.rd(i, 1)) } else { (self.rd(i, 1), self.rd(i, 2)) };
                        let s = format!("{{ s64 p_ = (s64)(s32){} * (s64)(s32){}; u32 r_ = (u32)p_;", x, y);
                        self.l(&s);
                        self.wr(i, 0, "r_");
                        self.l("fk = HM_MULOV|32; fr = (p_ != (s32)p_); }");
                    }
                }
                self.flag = Some((FK::Mulov, 32));
            }
            M::Mul => {
                let x = self.rd(i, 0);
                let s = format!("{{ u64 p_ = (u64)eax * (u64){}; eax = (u32)p_; edx = (u32)(p_ >> 32); fk = HM_MULOV|32; fr = (edx != 0); }}", x);
                self.l(&s);
                self.flag = Some((FK::Mulov, 32));
            }
            M::Div | M::Idiv => {
                let x = self.rd(i, 0);
                let s = match (m, bits) {
                    (M::Div, 32) => format!("{{ u64 n_ = ((u64)edx << 32) | eax; u32 d_ = {}; eax = (u32)(n_ / d_); edx = (u32)(n_ % d_); }}", x),
                    (M::Idiv, 32) => format!("{{ s64 n_ = (s64)(((u64)edx << 32) | eax); s32 d_ = (s32){}; eax = (u32)(n_ / d_); edx = (u32)(n_ % d_); }}", x),
                    (M::Idiv, 16) => format!("{{ s32 n_ = (s32)((((u32)(u16)edx) << 16) | (u16)eax); s16 d_ = (s16){}; eax = (eax & 0xffff0000u) | (u16)(n_ / d_); edx = (edx & 0xffff0000u) | (u16)(n_ % d_); }}", x),
                    _ => { self.unimpl.entry(format!("{:?}{}", m, bits)).and_modify(|c| *c += 1).or_insert(1); "hm_unimpl();".into() }
                };
                self.l(&s);
                self.flag = None;
            }
            M::Cwde => self.l("eax = (u32)(s32)(s16)eax;"),
            M::Cdq => self.l("edx = (u32)((s32)eax >> 31);"),
            M::Cwd => self.l("edx = (edx & 0xffff0000u) | (((s16)eax < 0) ? 0xffffu : 0);"),
            M::Bsr => {
                let x = self.rd(i, 1);
                let d = reg32(i.op0_register());
                let s = format!("{{ u32 s_ = {}; if (s_) {} = 31 - __builtin_clz(s_); fk = HM_LOGIC|32; fr = s_; }}", x, d);
                self.l(&s);
                self.flag = Some((FK::Logic, 32));
            }
            M::Bt => {
                let x = self.rd(i, 0);
                let y = self.rd(i, 1);
                let s = format!("fk = HM_BT|32; fr = ({} >> ({} & 31)) & 1;", x, y);
                self.l(&s);
                self.flag = Some((FK::Bt, 32));
            }
            M::Xadd => {
                if !i.has_lock_prefix() || i.op0_kind() != OpKind::Memory { self.unimpl.entry("xadd".into()).and_modify(|c| *c += 1).or_insert(1); }
                let ad = Self::addr(i);
                let r = reg32(i.op1_register());
                let s = format!("{{ u32 b_ = {r}; u32 a_ = __atomic_fetch_add((u32*)(uptr)(u32){ad}, b_, __ATOMIC_SEQ_CST); {r} = a_; fk = HM_ADD|32; fa = a_; fb = b_; fr = a_ + b_; }}");
                self.l(&s);
                self.flag = Some((FK::Add, 32));
            }
            M::Cmpxchg => {
                let ad = Self::addr(i);
                let r = reg32(i.op1_register());
                let s = format!("{{ u32 e_ = eax; u32 o_ = e_; __atomic_compare_exchange_n((u32*)(uptr)(u32){ad}, &o_, {r}, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); eax = o_; fk = HM_SUB|32; fa = e_; fb = o_; fr = e_ - o_; }}");
                self.l(&s);
                self.flag = Some((FK::Sub, 32));
            }
            M::Sahf => { self.l("fk = HM_SAHF|32; fr = (eax >> 8) & 0xff;"); self.flag = Some((FK::Sahf, 32)); }
            M::Cpuid => self.l("hm_cpuid(&eax, &ebx, &ecx, &edx);"),
            M::Scasb => {
                // repne scasb (strlen idiom)
                self.l("if (ecx) { u8 b_; do { b_ = L8(edi); edi++; ecx--; } while (ecx && b_ != (u8)eax); fk = HM_SUB|8; fa = (u8)eax; fb = b_; fr = (u8)(fa - fb); }");
                self.flag = None;
            }
            M::Cmpsb => {
                self.l("if (ecx) { u8 x_, y_; do { x_ = L8(esi); y_ = L8(edi); esi++; edi++; ecx--; } while (ecx && x_ == y_); fk = HM_SUB|8; fa = x_; fb = y_; fr = (u8)(x_ - y_); }");
                self.flag = None;
            }
            M::Stosd => self.l("while (ecx) { L32(edi) = eax; edi += 4; ecx--; }"),
            M::Movsd if i.op_count() == 2 && i.op0_kind() == OpKind::MemoryESEDI => {
                self.l("while (ecx) { L32(edi) = L32(esi); edi += 4; esi += 4; ecx--; }");
            }
            M::Movd | M::Movq | M::Movss | M::Movsd => {
                // Low-lane xmm moves only.
                let xb = if matches!(m, M::Movd | M::Movss) { 32 } else { 64 };
                if i.op0_kind() == OpKind::Register && i.op0_register().is_xmm() {
                    let x = format!("X{}", i.op0_register().number());
                    let src = if i.op1_kind() == OpKind::Register && i.op1_register().is_xmm() {
                        format!("X{}", i.op1_register().number())
                    } else if xb == 64 { format!("L64({})", Self::addr(i)) } else { format!("(u64){}", self.rd(i, 1)) };
                    let s = format!("{} = {};", x, src);
                    self.l(&s);
                } else {
                    let x = format!("X{}", i.op1_register().number());
                    if xb == 64 {
                        let s = format!("L64({}) = {};", Self::addr(i), x);
                        self.l(&s);
                    } else {
                        let v = format!("(u32){}", x);
                        self.wr(i, 0, &v);
                    }
                }
            }
            M::Cvttsd2si | M::Cvttss2si => {
                let src = if i.op1_kind() == OpKind::Register {
                    let x = format!("X{}", i.op1_register().number());
                    if m == M::Cvttsd2si { format!("hm_d64({})", x) } else { format!("(double)hm_u2f((u32){})", x) }
                } else if m == M::Cvttsd2si { format!("LF64({})", Self::addr(i)) } else { format!("(double)LF32({})", Self::addr(i)) };
                let v = format!("hm_cvtt32({})", src);
                self.wr(i, 0, &v);
            }
            M::Setb | M::Setae | M::Sete | M::Setne | M::Setbe | M::Seta | M::Sets | M::Setns | M::Setp
            | M::Setnp | M::Setl | M::Setge | M::Setle | M::Setg | M::Seto | M::Setno => {
                let c = self.cond(i.condition_code());
                let v = format!("({}) ? 1u : 0u", c);
                self.wr(i, 0, &v);
            }
            M::Cmovb | M::Cmovae | M::Cmove | M::Cmovne | M::Cmovbe | M::Cmova | M::Cmovs | M::Cmovns
            | M::Cmovp | M::Cmovnp | M::Cmovl | M::Cmovge | M::Cmovle | M::Cmovg | M::Cmovo | M::Cmovno => {
                let c = self.cond(i.condition_code());
                let v = self.rd(i, 1);
                let s = format!("if ({}) {} = {};", c, reg32(i.op0_register()), v);
                self.l(&s);
            }
            M::Jmp => match i.flow_control() {
                FlowControl::UnconditionalBranch => { let s = format!("goto L_{:08x};", i.near_branch32()); self.l(&s); }
                _ => {
                    let t = self.rd(i, 0);
                    let s = format!("switch ({}) {{", t);
                    self.l(&s);
                    if let Some(tab) = fc.tables.get(&a) {
                        let set: BTreeSet<u32> = tab.iter().copied().collect();
                        for x in set { let s = format!("  case {:#x}u: goto L_{:08x};", x, x); self.l(&s); }
                    }
                    let s = format!("  default: hm_bad_jump({:#x}u, {});", a, t);
                    self.l(&s);
                    self.l("}");
                }
            },
            M::Call => {
                match i.flow_control() {
                    // PIC helper `mov reg, [esp]; ret`: reg = return address.
                    FlowControl::Call if self.pc_thunk_reg(i.near_branch32()).is_some() => {
                        let r = self.pc_thunk_reg(i.near_branch32()).unwrap();
                        let s = format!("{} = {:#x}u;", r, i.next_ip32());
                        self.l(&s);
                    }
                    FlowControl::Call if !self.p.by_addr.contains_key(&i.near_branch32())
                        && !self.p.img.imports.contains_key(&i.near_branch32()) => {
                        let s = format!("hm_unknown_call({:#x}u);", i.near_branch32());
                        self.l(&s);
                    }
                    FlowControl::Call => {
                        let (n, rd, imm) = self.call_target(i.near_branch32());
                        let rd = rd.max(Program::call_reads_st0(fc, k));
                        let s = format!("{{ u64 r_ = {}(esp - 4, eax, ecx, edx); eax = (u32)r_; edx = (u32)(r_ >> 32); }}", n);
                        self.l(&s);
                        self.after_call(rd, imm);
                    }
                    _ => {
                        let t = self.rd(i, 0);
                        let rd = Program::call_reads_st0(fc, k);
                        let s = format!("{{ u32 t_ = {}; hm_retimm = 0; u64 r_ = hm_icall(t_)(esp - 4, eax, ecx, edx); eax = (u32)r_; edx = (u32)(r_ >> 32); }}", t);
                        self.l(&s);
                        self.after_call(rd, None);
                    }
                }
            }
            M::Ret => {
                if fc.ret_imm != 0 { let s = format!("hm_retimm = {};", fc.ret_imm); self.l(&s); }
                if fc.ret_depth == 1 && self.depth >= 1 { let s = format!("hm_fret = F{};", self.depth - 1); self.l(&s); }
                self.l("return (u64)eax | ((u64)edx << 32);");
            }
            _ if i.flow_control() == FlowControl::ConditionalBranch => {
                let c = self.cond(i.condition_code());
                let s = format!("if ({}) goto L_{:08x};", c, i.near_branch32());
                self.l(&s);
            }
            _ if format!("{:?}", m).starts_with('F') => self.x87(i),
            _ => {
                let key = crate::survey::sig(i);
                *self.unimpl.entry(key).or_insert(0) += 1;
                let s = format!("hm_unimpl_at({:#x}u);", a);
                self.l(&s);
            }
        }
    }

    fn x87(&mut self, i: &Instruction) {
        use Mnemonic as M;
        let m = i.mnemonic();
        let d = self.depth;
        let memf = |i: &Instruction| -> String {
            let b = i.memory_size().size() * 8;
            if b == 32 { format!("(double)LF32({})", Self::addr(i)) } else { format!("LF64({})", Self::addr(i)) }
        };
        let push = |s: &mut Self, v: String| {
            let line = format!("F{} = {};", s.depth, v);
            s.l(&line);
            s.depth += 1;
        };
        match m {
            M::Fld => {
                let v = if i.op0_kind() == OpKind::Memory { memf(i) } else { self.st(i.op0_register()) };
                push(self, v);
            }
            M::Fild => {
                let b = i.memory_size().size() * 8;
                let v = format!("(double)(s{})L{}({})", b, b, Self::addr(i));
                push(self, v);
            }
            M::Fld1 => push(self, "1.0".into()),
            M::Fldz => push(self, "0.0".into()),
            M::Fst | M::Fstp => {
                let top = format!("F{}", d - 1);
                if i.op0_kind() == OpKind::Memory {
                    let b = i.memory_size().size() * 8;
                    let s = if b == 32 { format!("LF32({}) = (float){};", Self::addr(i), top) } else { format!("LF64({}) = {};", Self::addr(i), top) };
                    self.l(&s);
                } else {
                    let dst = self.st(i.op0_register());
                    if dst != top { let s = format!("{} = {};", dst, top); self.l(&s); }
                }
                if m == M::Fstp { self.depth -= 1; }
            }
            M::Fistp | M::Fist => {
                let b = i.memory_size().size() * 8;
                let s = format!("L{}({}) = (u{})hm_fist{}(F{});", b, Self::addr(i), b, b, d - 1);
                self.l(&s);
                if m == M::Fistp { self.depth -= 1; }
            }
            M::Fxch => {
                let o = self.st(i.op1_register());
                let s = format!("{{ double t_ = F{}; F{} = {}; {} = t_; }}", d - 1, d - 1, o, o);
                self.l(&s);
            }
            M::Fadd | M::Fsub | M::Fsubr | M::Fmul | M::Fdiv | M::Fdivr
            | M::Faddp | M::Fsubp | M::Fsubrp | M::Fmulp | M::Fdivp | M::Fdivrp => {
                let (dst, src) = if i.op0_kind() == OpKind::Memory {
                    (format!("F{}", d - 1), memf(i))
                } else if i.op_count() == 2 {
                    (self.st(i.op0_register()), self.st(i.op1_register()))
                } else {
                    (format!("F{}", d - 1), self.st(i.op0_register()))
                };
                let e = match m {
                    M::Fadd | M::Faddp => format!("{} + {}", dst, src),
                    M::Fsub | M::Fsubp => format!("{} - {}", dst, src),
                    M::Fsubr | M::Fsubrp => format!("{} - {}", src, dst),
                    M::Fmul | M::Fmulp => format!("{} * {}", dst, src),
                    M::Fdiv | M::Fdivp => format!("{} / {}", dst, src),
                    _ => format!("{} / {}", src, dst),
                };
                let s = format!("{} = {};", dst, e);
                self.l(&s);
                if matches!(m, M::Faddp | M::Fsubp | M::Fsubrp | M::Fmulp | M::Fdivp | M::Fdivrp) { self.depth -= 1; }
            }
            M::Fucomi | M::Fucomip | M::Fcomi | M::Fcomip => {
                let o = self.st(i.op1_register());
                let s = format!("fk = HM_FCMP|32; fda = F{}; fdb = {};", d - 1, o);
                self.l(&s);
                self.flag = Some((FK::Fcmp, 32));
                if matches!(m, M::Fucomip | M::Fcomip) { self.depth -= 1; }
            }
            M::Fchs => { let s = format!("F{0} = -F{0};", d - 1); self.l(&s); }
            M::Fabs => { let s = format!("F{0} = __builtin_fabs(F{0});", d - 1); self.l(&s); }
            M::Fsqrt => { let s = format!("F{0} = __builtin_sqrt(F{0});", d - 1); self.l(&s); }
            M::Frndint => { let s = format!("F{0} = hm_frndint(F{0});", d - 1); self.l(&s); }
            M::Fprem | M::Fprem1 => {
                let f = if m == M::Fprem { "__builtin_fmod" } else { "__builtin_remainder" };
                let s = format!("F{0} = {1}(F{0}, F{2}); hm_fsw = 0;", d - 1, f, d - 2);
                self.l(&s);
            }
            M::Fcmovb | M::Fcmove | M::Fcmovbe | M::Fcmovu | M::Fcmovnb | M::Fcmovne | M::Fcmovnbe | M::Fcmovnu => {
                let c = self.cond(Self::fcc(m));
                let o = self.st(i.op1_register());
                let s = format!("if ({}) F{} = {};", c, d - 1, o);
                self.l(&s);
            }
            // Hardware keeps bits 0x1f3f and always reads bit 6 back as 1 (fldcw 0x133f -> fnstcw 0x137f).
            M::Fldcw => { let s = format!("hm_fpcw = (L16({}) & 0x1f3fu) | 0x40u;", Self::addr(i)); self.l(&s); }
            M::Fnstcw => { let s = format!("L16({}) = (u16)hm_fpcw;", Self::addr(i)); self.l(&s); }
            M::Fnstsw => { self.wr(i, 0, "hm_fsw"); }
            _ => {
                let key = crate::survey::sig(i);
                *self.unimpl.entry(key).or_insert(0) += 1;
                let s = format!("hm_unimpl_at({:#x}u);", i.ip32());
                self.l(&s);
            }
        }
        if self.depth < 0 || self.depth > 8 {
            let s = format!("/* x87 depth {} */", self.depth);
            self.l(&s);
            self.depth = self.depth.clamp(0, 8);
        }
    }
}
